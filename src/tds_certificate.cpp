#include "tds_certificate.hpp"

#include "tds_session.hpp"

#include "duckdb/common/file_system.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/secret/secret.hpp"
#include "duckdb/main/secret/secret_manager.hpp"

#include <openssl/crypto.h>
#include <openssl/evp.h>

namespace duckdb {
namespace tsql {
namespace door {

namespace {

constexpr const char *SECRET_TYPE = "tsql_certificate";
//! Far above any chain of certificates: a larger file is another one, named by mistake
constexpr idx_t MAX_PEM_SIZE = 1ULL << 20;

//! Tells two pairs apart without keeping a key
string Digest(const TdsPemPair &pair) {
	string result;
	for (auto text : {&pair.certificate, &pair.key}) {
		unsigned char hash[EVP_MAX_MD_SIZE];
		unsigned size = 0;
		if (EVP_Digest(text->data(), text->size(), hash, &size, EVP_sha256(), nullptr) != 1) {
			throw IOException("no SHA-256");
		}
		result.append(const_char_ptr_cast(hash), size);
	}
	return result;
}

string TextOption(const CreateSecretInput &input, const char *name) {
	auto entry = input.options.find(name);
	if (entry == input.options.end() || entry->second.IsNull() || entry->second.ToString().empty()) {
		throw InvalidInputException("%s: %s is missing", SECRET_TYPE, StringUtil::Upper(name));
	}
	return entry->second.ToString();
}

unique_ptr<BaseSecret> CreateCertificate(ClientContext &, CreateSecretInput &input) {
	TdsPemPair pair;
	pair.certificate = TextOption(input, "cert");
	pair.key = TextOption(input, "key");
	auto fault = TdsPairFault::NONE;
	if (!TdsTlsContext::Make(pair.certificate, pair.key, fault)) {
		throw InvalidInputException("%s: %s", SECRET_TYPE, TdsFaultText(fault));
	}
	auto secret = make_uniq<KeyValueSecret>(input.scope, input.type, input.provider, input.name);
	secret->secret_map["cert"] = Value(pair.certificate);
	secret->secret_map["key"] = Value(pair.key);
	secret->redact_keys = {"key"};
	return std::move(secret);
}

} // namespace

TdsPemPair::~TdsPemPair() {
	OPENSSL_cleanse(&key[0], key.size());
}

string ReadPemFile(FileSystem &files, const string &path) {
	auto file = files.OpenFile(path, FileFlags::FILE_FLAGS_READ);
	auto size = file->GetFileSize();
	if (size == 0 || size > MAX_PEM_SIZE) {
		throw InvalidInputException("%s is not in PEM format", path);
	}
	string text(size, '\0');
	file->Read(data_ptr_cast(&text[0]), size, 0);
	return text;
}

//===--------------------------------------------------------------------===//
// Secret
//===--------------------------------------------------------------------===//

void RegisterTsqlCertificateSecret(ExtensionLoader &loader) {
	SecretType type;
	type.name = SECRET_TYPE;
	type.deserializer = KeyValueSecret::Deserialize<KeyValueSecret>;
	type.default_provider = "config";
	type.extension = "tsql";
	loader.RegisterSecretType(type);

	CreateSecretFunction function = {SECRET_TYPE, "config", CreateCertificate, {}};
	function.named_parameters["cert"] = LogicalType::VARCHAR;
	function.named_parameters["key"] = LogicalType::VARCHAR;
	loader.RegisterFunction(function);
}

void ReadCertificateSecret(DatabaseInstance &instance, CatalogTransaction transaction, const string &name,
                           TdsPemPair &pair) {
	auto entry = SecretManager::Get(instance).GetSecretByName(transaction, name);
	auto secret = entry && entry->secret->GetType() == SECRET_TYPE
	                  ? dynamic_cast<const KeyValueSecret *>(entry->secret.get())
	                  : nullptr;
	if (!secret) {
		throw InvalidInputException("there is no secret \"%s\" of the type %s", name, SECRET_TYPE);
	}
	pair.certificate = secret->TryGetValue("cert").ToString();
	pair.key = secret->TryGetValue("key").ToString();
}

//===--------------------------------------------------------------------===//
// Certificate
//===--------------------------------------------------------------------===//

TdsCertificate::TdsCertificate(shared_ptr<TdsTlsContext> first)
    : current(std::move(first)), expires(current->Expires()), taken(Timestamp::GetCurrentTimestamp()) {
}

shared_ptr<TdsTlsContext> TdsCertificate::Current() const {
	lock_guard<mutex> guard(lock);
	return current;
}

TdsPairFault TdsCertificate::Use(const string &certificate, const string &key) {
	auto result = TdsPairFault::NONE;
	auto next = TdsTlsContext::Make(certificate, key, result);
	// the old one goes after the lock
	lock_guard<mutex> guard(lock);
	if (!current) {
		return TdsPairFault::STOPPED;
	}
	if (next) {
		current.swap(next);
		expires = current->Expires();
		taken = Timestamp::GetCurrentTimestamp();
		fault = TdsPairFault::NONE;
	}
	return result;
}

void TdsCertificate::Note(TdsPairFault fault_p) {
	lock_guard<mutex> guard(lock);
	fault = fault_p;
}

void TdsCertificate::Close() {
	lock_guard<mutex> guard(lock);
	current.reset();
}

void TdsCertificate::Read(TdsDoorNumbers &numbers) const {
	lock_guard<mutex> guard(lock);
	numbers.certificate_expires = expires;
	numbers.certificate_taken = taken;
	numbers.certificate_error = TdsFaultWord(fault);
}

//===--------------------------------------------------------------------===//
// Follower
//===--------------------------------------------------------------------===//

TdsCertificateFollower::TdsCertificateFollower(shared_ptr<TdsCertificate> certificate_p, source_t source_p,
                                               report_t report_p, const TdsPemPair &served_p,
                                               std::chrono::milliseconds interval_p)
    : certificate(std::move(certificate_p)), source(std::move(source_p)), report(std::move(report_p)),
      interval(interval_p), served(Digest(served_p)) {
}

void TdsCertificateFollower::Start() {
	thread = TdsThread([this] {
		MarkDoorThread();
		Run();
	});
}

void TdsCertificateFollower::Stop() {
	{
		lock_guard<mutex> guard(lock);
		stopping = true;
		changed.notify_all();
	}
	if (thread.Joinable()) {
		thread.Join();
	}
}

void TdsCertificateFollower::Run() {
	while (true) {
		{
			std::unique_lock<mutex> guard(lock);
			if (changed.wait_for(guard, interval, [&] { return stopping; })) {
				return;
			}
		}
		try {
			Look();
		} catch (std::exception &) {
			// no memory for it now: the next look may do better
		}
	}
}

void TdsCertificateFollower::Look() {
	auto fault = TdsPairFault::NONE;
	string digest;
	{
		TdsPemPair pair;
		try {
			source(pair);
			digest = Digest(pair);
		} catch (std::exception &) {
			fault = TdsPairFault::UNREADABLE;
		}
		if (fault == TdsPairFault::NONE && digest != served) {
			fault = certificate->Use(pair.certificate, pair.key);
		}
	}
	if (fault == TdsPairFault::NONE) {
		// a new pair, or the one in use again
		served = digest;
		suspicion = TdsPairFault::NONE;
		certificate->Note(TdsPairFault::NONE);
		return;
	}
	if (fault != suspicion || digest != suspect) {
		// it may have been read between its two writes
		suspicion = fault;
		suspect = digest;
		reported = false;
		return;
	}
	if (!reported) {
		reported = true;
		certificate->Note(fault);
		report(fault);
	}
}

} // namespace door
} // namespace tsql
} // namespace duckdb
