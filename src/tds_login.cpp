#include "tds_login.hpp"

#include "duckdb/catalog/catalog_transaction.hpp"
#include "duckdb/common/types/blob.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/secret/secret.hpp"
#include "duckdb/main/secret/secret_manager.hpp"

#include "tds/encoding/utf16.hpp"

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>

namespace duckdb {
namespace tsql {
namespace door {

namespace {

const char *const SECRET_TYPE = "tsql_login";
//! The only parameters accepted: others would make a known login cost another time than an unknown one
const char *const VERIFIER_PREFIX = "$scrypt$ln=14,r=8,p=5$";
constexpr uint64_t SCRYPT_N = 1 << 14;
constexpr uint64_t SCRYPT_R = 8;
constexpr uint64_t SCRYPT_P = 5;
constexpr uint64_t SCRYPT_MEMORY = 64 << 20;
constexpr idx_t SALT_SIZE = 16;
constexpr idx_t HASH_SIZE = 32;
//! What LOGIN7 can carry, in UTF-16 units
constexpr idx_t MAX_LOGIN_LENGTH = 128;

string Scrypt(const string &password, const string &salt) {
	string hash(HASH_SIZE, '\0');
	if (EVP_PBE_scrypt(password.data(), password.size(), const_data_ptr_cast(salt.data()), salt.size(), SCRYPT_N,
	                   SCRYPT_R, SCRYPT_P, SCRYPT_MEMORY, data_ptr_cast(&hash[0]), hash.size()) != 1) {
		throw IOException("tsql_login: scrypt failed");
	}
	return hash;
}

bool ParseVerifier(const string &verifier, string &salt, string &hash) {
	if (!StringUtil::StartsWith(verifier, VERIFIER_PREFIX)) {
		return false;
	}
	auto parts = StringUtil::Split(verifier.substr(strlen(VERIFIER_PREFIX)), '$');
	if (parts.size() != 2) {
		return false;
	}
	try {
		salt = Blob::FromBase64(string_t(parts[0]));
		hash = Blob::FromBase64(string_t(parts[1]));
	} catch (std::exception &) {
		return false;
	}
	return salt.size() == SALT_SIZE && hash.size() == HASH_SIZE;
}

string LoginScope(const string &user) {
	return "login:" + user;
}

string TextOption(const CreateSecretInput &input, const char *name) {
	auto entry = input.options.find(name);
	if (entry == input.options.end() || entry->second.IsNull()) {
		return string();
	}
	return entry->second.ToString();
}

void CheckLength(const string &text, const char *name) {
	if (text.empty()) {
		throw InvalidInputException("tsql_login: %s is missing", name);
	}
	if (tds::encoding::Utf16LEByteLength(text) / 2 > MAX_LOGIN_LENGTH) {
		throw InvalidInputException("tsql_login: %s is longer than %d characters", name, MAX_LOGIN_LENGTH);
	}
}

unique_ptr<BaseSecret> CreateTsqlLogin(ClientContext &, CreateSecretInput &input) {
	auto user = TextOption(input, "user");
	CheckLength(user, "USER");
	auto password = TextOption(input, "password");
	auto verifier = TextOption(input, "verifier");
	if (password.empty() == verifier.empty()) {
		throw InvalidInputException("tsql_login: give either PASSWORD or VERIFIER");
	}
	if (verifier.empty()) {
		CheckLength(password, "PASSWORD");
		verifier = MakeTsqlVerifier(password);
	} else {
		string salt;
		string hash;
		if (!ParseVerifier(verifier, salt, hash)) {
			throw InvalidInputException("tsql_login: VERIFIER must be %s<salt>$<hash>, with %d and %d bytes in base64",
			                            VERIFIER_PREFIX, SALT_SIZE, HASH_SIZE);
		}
	}
	auto scope = input.scope;
	if (scope.empty()) {
		scope.push_back(LoginScope(user));
	}
	auto secret = make_uniq<KeyValueSecret>(scope, input.type, input.provider, input.name);
	secret->secret_map["user"] = Value(user);
	secret->secret_map["verifier"] = Value(verifier);
	secret->TrySetValue("claims", input);
	secret->redact_keys = {"verifier"};
	return std::move(secret);
}

} // namespace

idx_t TsqlLoginMemory() {
	return 128 * SCRYPT_R * (SCRYPT_N + SCRYPT_P); // RFC 7914
}

string MakeTsqlVerifier(const string &password) {
	string salt(SALT_SIZE, '\0');
	if (RAND_bytes(data_ptr_cast(&salt[0]), NumericCast<int>(salt.size())) != 1) {
		throw IOException("tsql_login: no random bytes");
	}
	auto hash = Scrypt(password, salt);
	return VERIFIER_PREFIX + Blob::ToBase64(string_t(salt)) + "$" + Blob::ToBase64(string_t(hash));
}

static TdsClaims ReadClaims(const Value &value) {
	TdsClaims result;
	if (value.IsNull()) {
		return result;
	}
	for (auto &entry : MapValue::GetChildren(value)) {
		auto &claim = StructValue::GetChildren(entry);
		vector<string> values;
		if (!claim[1].IsNull()) {
			for (auto &element : ListValue::GetChildren(claim[1])) {
				if (!element.IsNull()) {
					values.push_back(element.ToString());
				}
			}
		}
		result.emplace_back(claim[0].ToString(), std::move(values));
	}
	return result;
}

bool CheckTsqlLogin(ClientContext &context, const string &user, const string &password,
                    optional_ptr<TdsClaims> claims) {
	// checked against when there is no such login
	string salt(SALT_SIZE, '\0');
	string expected(HASH_SIZE, '\0');
	bool known = false;
	context.RunFunctionInTransaction([&] {
		auto transaction = CatalogTransaction::GetSystemCatalogTransaction(context);
		auto match = SecretManager::Get(context).LookupSecret(transaction, LoginScope(user), SECRET_TYPE);
		if (!match.HasMatch()) {
			return;
		}
		auto secret = dynamic_cast<const KeyValueSecret *>(&match.GetSecret());
		// scopes match by prefix: the secret of "eq" is found for "eq_reader" too
		if (!secret || secret->TryGetValue("user").ToString() != user) {
			return;
		}
		string found_salt;
		string found_hash;
		if (ParseVerifier(secret->TryGetValue("verifier").ToString(), found_salt, found_hash)) {
			salt = std::move(found_salt);
			expected = std::move(found_hash);
			known = true;
			if (claims) {
				*claims = ReadClaims(secret->TryGetValue("claims"));
			}
		}
	});
	auto hash = Scrypt(password, salt);
	bool equal = CRYPTO_memcmp(hash.data(), expected.data(), HASH_SIZE) == 0;
	return known && equal && !password.empty();
}

void RegisterTsqlLoginSecret(ExtensionLoader &loader) {
	SecretType type;
	type.name = SECRET_TYPE;
	type.deserializer = KeyValueSecret::Deserialize<KeyValueSecret>;
	type.default_provider = "config";
	type.extension = "tsql";
	loader.RegisterSecretType(type);

	CreateSecretFunction function = {SECRET_TYPE, "config", CreateTsqlLogin, {}};
	function.named_parameters["user"] = LogicalType::VARCHAR;
	function.named_parameters["password"] = LogicalType::VARCHAR;
	function.named_parameters["verifier"] = LogicalType::VARCHAR;
	function.named_parameters["claims"] =
	    LogicalType::MAP(LogicalType::VARCHAR, LogicalType::LIST(LogicalType::VARCHAR));
	loader.RegisterFunction(function);
}

} // namespace door
} // namespace tsql
} // namespace duckdb
