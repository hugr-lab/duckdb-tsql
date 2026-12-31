#include "tds_connection.hpp"

#include "duckdb/logging/logger.hpp"

#include <openssl/crypto.h>

#include <system_error>

namespace duckdb {
namespace tsql {
namespace door {

namespace {

//! Before the login nobody answers for the memory, so a message has room for what drivers send, tokens too, and no more
constexpr idx_t MAX_PRELOGIN = 4096;
constexpr idx_t MAX_LOGIN = 128ULL << 10;
//! A request that runs has a thread of its own, so this bounds the threads of one client
constexpr idx_t MAX_MARS_SESSIONS = 32;
constexpr idx_t DEFAULT_PACKET = 4096;
constexpr idx_t MIN_PACKET = 512;
//! Below a TLS record (16384) with room to spare: Microsoft's drivers fail to encrypt their own requests in packets
//! close to it. What SQL Server gives them too (specs/002-tds-door)
constexpr idx_t MAX_PACKET = 16192;
constexpr idx_t MAX_PACKET_TDS8 = 32767;

constexpr uint8_t ENVIRONMENT_DATABASE = 1;
constexpr uint8_t ENVIRONMENT_LANGUAGE = 2;
constexpr uint8_t ENVIRONMENT_PACKET_SIZE = 4;
constexpr uint8_t ENVIRONMENT_COLLATION = 7;

//! Latin1_General_100_BIN2_UTF8, as in the column descriptions
TdsBytes ServerCollation() {
	return {0x09, 0x04, 0x00, 0x26, 0x00};
}

//! 14, as SQL Server has for a login that failed
constexpr uint8_t REFUSED_SEVERITY = 14;

//! For a program too: after the last blank the names, joined by commas and percent-encoded, so neither is inside of
//! one. `told` of them fit, from the first on
string OtherGroupText(const vector<string> &groups, idx_t &told) {
	string result = TdsError::OTHER_GROUP_TEXT;
	for (told = 0; told < groups.size(); told++) {
		auto name = (told > 0 ? "," : "") + StringUtil::URLEncode(groups[told]);
		if (result.size() + name.size() > TdsWriter::MAX_MESSAGE_UNITS) {
			break;
		}
		result += name;
	}
	return result;
}

} // namespace

TdsDoorServices::TdsDoorServices(shared_ptr<TdsReferences> references_p, shared_ptr<TdsCertificate> certificate_p,
                                 idx_t cores)
    : references(std::move(references_p)), certificate(std::move(certificate_p)), password_checks(cores),
      meters(make_shared_ptr<TdsDoorMeters>(references->Memory(), certificate)) {
}

void TdsDoorServices::Log(const string &who, const string &text) const noexcept {
	try {
		if (auto instance = references->Lock()) {
			LogWarning(Logger::Get(*instance), who + ": " + text);
		}
	} catch (...) { // NOLINT: an entry that cannot be written is lost
	}
}

void TdsConnection::SendMessage(const TdsBytes &body) {
	TdsBuffer packets(services.meters->memory);
	idx_t position = 0;
	uint8_t packet_id = 1;
	while (!AppendTdsPacket(body, position, true, lane_context.packet_size, lane_context.spid, packet_id, packets)) {
	}
	channel.Write(packets.Data(), packets.Size(), lane_context.packet_size);
}

//===--------------------------------------------------------------------===//
// Login
//===--------------------------------------------------------------------===//

TdsConnection::TdsConnection(TdsDoorServices &services_p, unique_ptr<TdsSocket> socket)
    : services(services_p), channel(std::move(socket), services.meters->memory),
      session(services.references, services.meters->memory, services.sizes.answer_piece),
      lane_context(channel, session, services.sizes, services.meters), login_charge(services.meters->memory),
      packet(services.meters->memory) {
	address = channel.Socket().PeerAddress();
	lane_context.log = [this](const string &text) {
		services.Log(address, text);
	};
}

TdsConnection::~TdsConnection() {
	EndLanes();
}

TdsBytes TdsConnection::ReadLoginMessage(TdsPacketType expected, idx_t limit) {
	TdsBytes body;
	while (true) {
		uint8_t header[TDS_PACKET_HEADER];
		channel.Read(header, sizeof(header));
		idx_t length = idx_t(header[2]) << 8 | header[3];
		if (header[0] != static_cast<uint8_t>(expected)) {
			throw TdsDisconnect("another message than the login needs");
		}
		if (length < TDS_PACKET_HEADER || body.size() + length - TDS_PACKET_HEADER > limit) {
			throw TdsDisconnect("a login message of a wrong size");
		}
		auto at = body.size();
		if (body.capacity() < at + length) {
			// not by the vector itself: it would leave a password or a token behind
			TdsBytes larger;
			larger.reserve(2 * (at + length));
			larger.insert(larger.end(), body.begin(), body.end());
			OPENSSL_cleanse(body.data(), body.size());
			body.swap(larger);
		}
		body.resize(at + length - TDS_PACKET_HEADER);
		login_charge.Set(body.capacity());
		channel.Read(body.data() + at, length - TDS_PACKET_HEADER);
		if (header[1] & TDS_STATUS_LAST) {
			return body;
		}
	}
}

void TdsConnection::Refuse(uint32_t number, const string &text, const string &reason, uint8_t state) {
	TdsWriter errors;
	errors.WriteError(number, number == TdsError::BUSY ? 17 : REFUSED_SEVERITY, text, state);
	Refuse(errors, reason);
}

void TdsConnection::Refuse(TdsWriter &errors, const string &reason) {
	services.meters->failed_logins++;
	errors.WriteDone(TDS_DONE_ERROR);
	SendMessage(errors.bytes);
	throw TdsDisconnect(reason);
}

TdsPasswordChecks::TdsPasswordChecks(idx_t cores) : at_once(cores < 3 ? 1 : MinValue<idx_t>(cores - 1, MAX_AT_ONCE)) {
}

void TdsPasswordChecks::Begin(const TdsSocket &socket) {
	std::unique_lock<mutex> guard(lock);
	const auto ticket = next_ticket++;
	waiting.insert(ticket);
	try {
		// without an order the first to come could wait until its deadline while later ones pass
		while (true) {
			auto wait = std::chrono::milliseconds(socket.NextWait());
			if (socket.Left()) {
				throw TdsDisconnect("the client left");
			}
			if (running < at_once && *waiting.begin() == ticket) {
				break;
			}
			ended.wait_for(guard, wait);
		}
	} catch (...) {
		waiting.erase(ticket);
		ended.notify_all();
		throw;
	}
	waiting.erase(ticket);
	running++;
	// the next one may have a turn as well
	ended.notify_all();
}

void TdsPasswordChecks::End() {
	{
		lock_guard<mutex> guard(lock);
		running--;
	}
	ended.notify_all();
}

TdsPasswordChecks::~TdsPasswordChecks() {
	Stop();
}

void TdsPasswordChecks::Run(const std::function<void()> &work) {
	Job job(work);
	{
		std::unique_lock<mutex> guard(lock);
		if (HasThread()) {
			jobs.emplace_back(job);
			came.notify_one();
			// to its end, whatever happens to the client: the work uses what is the caller's
			done.wait(guard, [&] { return job.done; });
			if (job.failure) {
				std::rethrow_exception(job.failure);
			}
			return;
		}
	}
	work();
}

bool TdsPasswordChecks::HasThread() {
	if (!stopping && threads.size() < MinValue<idx_t>(running, at_once)) {
		// before there is a thread: one that has no place in the list could not be joined
		threads.reserve(at_once);
		try {
			threads.push_back(TdsThread([this] {
				MarkDoorThread();
				Work();
			}));
		} catch (std::system_error &) {
			// those there are do it one after another
		}
	}
	return !threads.empty();
}

void TdsPasswordChecks::Work() {
	std::unique_lock<mutex> guard(lock);
	while (true) {
		came.wait(guard, [&] { return stopping || !jobs.empty(); });
		if (jobs.empty()) {
			return;
		}
		auto &job = jobs.front().get();
		jobs.pop_front();
		guard.unlock();
		std::exception_ptr failure;
		try {
			job.work();
		} catch (...) {
			failure = std::current_exception();
		}
		guard.lock();
		job.failure = failure;
		job.done = true;
		done.notify_all();
	}
}

void TdsPasswordChecks::Stop() {
	vector<TdsThread> leaving;
	{
		lock_guard<mutex> guard(lock);
		stopping = true;
		leaving.swap(threads);
	}
	came.notify_all();
	for (auto &thread : leaving) {
		thread.Join();
	}
}

void TdsConnection::FetchToken(TdsLogin &login, const string &refusal, const string &who) {
	TdsTokenSource source;
	string why;
	if (!TdsPlatformLink::TokenSource(*services.platform, login.user, source, why)) {
		Refuse(18456, refusal, who + "the platform names no source of tokens: " + why);
	}
	struct Waiting {
		explicit Waiting(TdsConnection &connection_p) : connection(connection_p) {
			connection.signs_in = false;
			connection.services.before_login--;
		}
		~Waiting() {
			connection.services.before_login++;
			connection.signs_in = true;
		}
		TdsConnection &connection;
	} waiting(*this);
	TdsTokenWaits::Place place(services.token_waits, address, channel.Socket(), services.max_without_token);
	if (!place.taken) {
		Refuse(TdsError::BUSY, TdsError::BUSY_TEXT, who + "too many clients that get a token");
	}
	TdsWriter info;
	info.WriteTokenSource(source.authority, source.resource);
	SendMessage(info.bytes);
	channel.Socket().SetDeadline(services.token_timeout);
	auto message = ReadLoginMessage(TdsPacketType::FEDERATED_TOKEN, MAX_LOGIN);
	login.token = TdsLogin::ParseToken(message);
	OPENSSL_cleanse(message.data(), message.size());
}

TdsTokenWaits::Place::Place(TdsTokenWaits &waits_p, const string &host, TdsSocket &socket_p, idx_t places)
    : waits(waits_p), socket(socket_p) {
	lock_guard<mutex> guard(waits.lock);
	auto &clients = waits.clients;
	if (clients.size() >= places) {
		unordered_map<string, idx_t> by_host;
		for (auto &client : clients) {
			by_host[client.host]++;
		}
		idx_t most = 0;
		for (idx_t i = 1; i < clients.size(); i++) {
			if (by_host[clients[i].host] > by_host[clients[most].host]) {
				most = i;
			}
		}
		if (clients.empty() || by_host[clients[most].host] <= by_host[host] + 1) {
			return;
		}
		clients[most].socket.get().Kill();
		clients.erase_at(most);
	}
	clients.push_back({host, socket});
	taken = true;
}

TdsTokenWaits::Place::~Place() {
	lock_guard<mutex> guard(waits.lock);
	for (idx_t i = 0; i < waits.clients.size(); i++) {
		if (&waits.clients[i].socket.get() == &socket) {
			waits.clients.erase_at(i);
			return;
		}
	}
}

bool TdsConnection::CheckPassword(const TdsLogin &login) {
	struct Turn {
		TdsPasswordChecks &checks;
		~Turn() {
			checks.End();
		}
	};
	services.password_checks.Begin(channel.Socket());
	Turn turn {services.password_checks};
	return session.CheckPassword(login.user, login.password, services.meters->memory->counted,
	                             [&](const std::function<void()> &work) { services.password_checks.Run(work); });
}

shared_ptr<TdsPlatformLink> TdsConnection::Authenticate(const TdsLogin &login, const string &refusal, const string &who,
                                                        std::chrono::steady_clock::time_point deadline) {
	if (!services.platform) {
		bool known = false;
		string failure;
		try {
			known = CheckPassword(login);
		} catch (TdsDisconnect &) {
			throw;
		} catch (std::exception &ex) {
			failure = ErrorData(ex).RawMessage();
		}
		if (!failure.empty()) {
			Refuse(18456, refusal, who + "the secrets cannot be read: " + failure);
		}
		if (!known) {
			Refuse(18456, refusal, who + "no such tsql_login secret, or another password");
		}
		string late;
		try {
			auto instance = services.references->Lock();
			if (instance && FindTdsPlatform(*instance)) {
				late = "a platform came after this door had started: start the door again";
			}
		} catch (std::exception &ex) {
			late = ErrorData(ex).RawMessage();
		}
		if (!late.empty()) {
			Refuse(18456, refusal, who + late);
		}
		return nullptr;
	}
	// it alone knows who may come in: the secrets of tsql_login are for a door without one
	const auto kind = login.federated ? TdsCredentialKind::TOKEN : TdsCredentialKind::PASSWORD;
	const auto &credential = login.federated ? login.token : login.password;
	const TdsPlatformLogin client {kind, login.user, credential, login.database, login.application, address, deadline};
	shared_ptr<TdsPlatformLink> link;
	vector<string> groups;
	string why;
	const auto answer = TdsPlatformLink::Open(*services.platform, client, lane_context.log, link, groups, why);
	// throws when the platform took longer than the login may
	channel.Socket().NextWait();
	switch (answer) {
	case TdsSignIn::OPEN:
		return link;
	case TdsSignIn::BUSY:
		Refuse(TdsError::BUSY, TdsError::BUSY_TEXT, who + "the platform is busy: " + why);
	case TdsSignIn::NO_ROOM:
		Refuse(TdsError::BUSY, TdsError::BUSY_TEXT, who + "this node has no room: " + why, TdsError::NO_ROOM_STATE);
	case TdsSignIn::OTHER_GROUP: {
		idx_t told = 0;
		auto text = OtherGroupText(groups, told);
		TdsWriter errors;
		if (told > 0) {
			errors.WriteError(TdsError::OTHER_GROUP, REFUSED_SEVERITY, text);
		}
		// last, as a client that came by itself expects it
		errors.WriteError(18456, REFUSED_SEVERITY, refusal);
		auto cut =
		    told < groups.size() ? " (told " + to_string(told) + " of " + to_string(groups.size()) + " groups)" : "";
		Refuse(errors, who + "it belongs to another resource group" + cut + ": " + why);
	}
	default:
		Refuse(18456, refusal, who + "the platform refused it: " + why);
	}
}

void TdsConnection::AcceptTls(bool inside_prelogin) {
	// this one to the end of the handshake, also when the door gets another meanwhile
	auto certificate = services.certificate->Current();
	if (!certificate) {
		throw TdsDisconnect("the door stops");
	}
	channel.AcceptTls(*certificate, inside_prelogin);
}

void TdsConnection::SignIn() {
	channel.Socket().SetDeadline(services.login_timeout);
	auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(services.login_timeout);
	bool strict = channel.StartsWithTls();
	silent = false;
	if (strict) {
		AcceptTls(false);
	}
	auto prelogin = TdsPrelogin::Parse(ReadLoginMessage(TdsPacketType::PRELOGIN, MAX_PRELOGIN));
	bool agrees = strict || prelogin.encryption == TdsEncryption::ON || prelogin.encryption == TdsEncryption::REQUIRED;
	// MSOLEDBSQL asks for MARS and refuses a server without it
	mars = prelogin.mars;
	const bool takes_tokens = services.platform && TdsPlatformLink::TakesTokens(*services.platform);
	const bool federated = takes_tokens && prelogin.federated;
	SendMessage(TdsPrelogin::Answer(agrees ? TdsEncryption::ON : TdsEncryption::REQUIRED, mars, federated));
	if (!strict) {
		if (prelogin.encryption == TdsEncryption::NOT_SUPPORTED) {
			throw TdsDisconnect("the client cannot encrypt");
		}
		AcceptTls(true);
	}

	auto message = ReadLoginMessage(TdsPacketType::LOGIN7, MAX_LOGIN);
	auto login = TdsLogin::Parse(message);
	OPENSSL_cleanse(message.data(), message.size());
	TdsBytes().swap(message);
	struct Wipe {
		TdsLogin &login;
		void Now() {
			for (auto secret : {&login.password, &login.token}) {
				OPENSSL_cleanse(&(*secret)[0], secret->size());
				secret->clear();
			}
		}
		~Wipe() {
			Now();
		}
	} wipe {login};
	auto who = "login \"" + login.user + "\": ";
	auto refusal = "Login failed for user '" +
	               (login.federated && login.user.empty() ? "<token-identified principal>" : login.user) + "'.";
	if (login.version < TDS_VERSION_74 && login.version != TDS_VERSION_80) {
		Refuse(18456, refusal, who + "the client speaks a TDS older than 7.4");
	}
	if (login.integrated) {
		Refuse(18456, refusal, who + "Windows authentication is not supported");
	}
	if (login.federated) {
		if (!takes_tokens) {
			Refuse(18456, refusal, who + "a token, which only a platform could check");
		}
		// before TLS anyone may have changed the answer
		if (login.federated_echo != federated) {
			Refuse(18456, refusal, who + "the client was told something else about tokens than the door said");
		}
		if (login.needs_token) {
			FetchToken(login, refusal, who);
			channel.Socket().SetDeadline(services.login_timeout);
			deadline = std::chrono::steady_clock::now() + std::chrono::seconds(services.login_timeout);
		}
		if (login.token.empty()) {
			Refuse(18456, refusal, who + "no token, or a kind of token the door does not know");
		}
	}
	auto platform = Authenticate(login, refusal, who, deadline);
	wipe.Now();
	const auto name = platform ? platform->Name() : login.user;
	try {
		session.Open(std::move(platform), name, login.utf8);
	} catch (std::exception &ex) {
		Refuse(18456, refusal, who + ErrorData(ex).RawMessage());
	}
	if (!session.OpenDatabase(login.database)) {
		Refuse(4060, "Cannot open database \"" + login.database + "\" requested by the login. The login failed.",
		       who + "no database \"" + login.database + "\"");
	}

	auto database = session.Database();
	idx_t asked = login.packet_size;
	if (asked == 0) {
		// a linked server lets 4 packets of MARS be on their way: over a network their size is its speed
		asked = mars ? MAX_PACKET : DEFAULT_PACKET;
	}
	asked = MaxValue<idx_t>(MIN_PACKET, MinValue<idx_t>(asked, strict ? MAX_PACKET_TDS8 : MAX_PACKET));
	lane_context.utf8 = login.utf8;
	lane_context.spid = session.Spid();
	TdsWriter answer;
	answer.WriteEnvironmentChange(ENVIRONMENT_DATABASE, database, "master");
	answer.WriteInfo(5701, "Changed database context to '" + database + "'.");
	answer.WriteEnvironmentChange(ENVIRONMENT_COLLATION, ServerCollation(), TdsBytes());
	answer.WriteEnvironmentChange(ENVIRONMENT_LANGUAGE, "us_english", "");
	answer.WriteInfo(5703, "Changed language setting to us_english.");
	answer.WriteLoginAck(login.version);
	answer.WriteEnvironmentChange(ENVIRONMENT_PACKET_SIZE, to_string(asked), to_string(DEFAULT_PACKET));
	answer.WriteFeatures(login.federated, login.utf8);
	answer.WriteDone(0);
	{
		// before the answer: a client that has it is in the list
		lock_guard<mutex> guard(info_lock);
		info = TdsClientInfo();
		info->id = services.references->NextClient();
		info->spid = lane_context.spid;
		info->login = name;
		info->application = login.application;
		info->address = address;
		info->started = timestamp_tz_t(Timestamp::GetCurrentTimestamp());
		services.meters->connections++;
		services.meters->connections_total++;
	}
	SendMessage(answer.bytes);
	lane_context.packet_size = asked;
	channel.Socket().SetDeadline(0);
}

//===--------------------------------------------------------------------===//
// Requests
//===--------------------------------------------------------------------===//

void TdsConnection::Serve() {
	try {
		SignIn();
		login_charge.Set(0);
		signed_in = true;
		signs_in = false;
		services.before_login--;
		ReadRequests();
	} catch (TdsDisconnect &ex) {
		if (!signed_in && !lane_context.dead) {
			services.Log(address, ex.what());
		}
	} catch (std::exception &ex) {
		services.Log(address, MessageOf(ex));
	}
	if (!signed_in) {
		services.before_login--;
	}
	{
		lock_guard<mutex> guard(info_lock);
		if (info) {
			services.meters->connections--;
		}
		info.reset();
	}
	if (signed_in) {
		// nobody reads the client any more, so nobody would end an answer that waits for it
		channel.Socket().Kill();
	}
	EndLanes();
	session.Close(stopped ? TdsSessionEnd::STOPPED : signed_in ? TdsSessionEnd::CLIENT : TdsSessionEnd::LOGIN);
	channel.Socket().Kill();
}

void TdsConnection::Describe(vector<TdsClientInfo> &out) {
	lock_guard<mutex> guard(info_lock);
	if (info) {
		out.push_back(*info);
		session.Describe(out.back().database, out.back().running);
	}
}

void TdsConnection::CheckPlatform() {
	// under the lock: the platform hears nothing of a session after its end
	lock_guard<mutex> guard(info_lock);
	if (info && (session.Ended() || session.GiveUp())) {
		lane_context.dead = true;
		channel.Socket().Kill();
	}
}

void TdsConnection::Kill() {
	stopped = true;
	lane_context.dead = true;
	channel.Socket().Kill();
}

int64_t TdsConnection::MillisecondsInTheWay() const {
	if (!signs_in || gave_up || !channel.Socket().AwaitsClient()) {
		return 0;
	}
	return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - came).count();
}

void TdsConnection::GiveUpLogin() {
	gave_up = true;
	channel.Socket().Kill();
}

void TdsConnection::EndLanes() {
	lane_context.dead = true;
	for (auto &lane : lanes) {
		lane.second->Interrupt();
	}
	lanes.clear();
}

void TdsConnection::ReadRequests() {
	uint8_t first;
	channel.Read(&first, 1);
	if (mars && first == SMP_MAGIC) {
		while (true) {
			ReadFrame();
			channel.Read(&first, 1);
			if (first != SMP_MAGIC) {
				throw TdsDisconnect("a packet outside of a MARS session");
			}
		}
	}
	// a client may ask for MARS and never use it
	lanes[0] = make_uniq<TdsLane>(lane_context, 0, false, 0);
	while (true) {
		packet.Resize(TDS_PACKET_HEADER);
		packet.Data()[0] = first;
		channel.Read(packet.Data() + 1, TDS_PACKET_HEADER - 1);
		idx_t length = idx_t(packet.Data()[2]) << 8 | packet.Data()[3];
		if (length < TDS_PACKET_HEADER) {
			throw TdsDisconnect("a packet shorter than its header");
		}
		packet.Resize(length);
		channel.Read(packet.Data() + TDS_PACKET_HEADER, length - TDS_PACKET_HEADER);
		lanes[0]->Receive(packet.Data(), length);
		channel.Read(&first, 1);
	}
}

void TdsConnection::ReadFrame() {
	TdsBytes header(SMP_HEADER - 1);
	channel.Read(header.data(), header.size());
	TdsReader reader(header);
	auto flags = reader.ReadByte();
	auto id = reader.ReadUInt16();
	idx_t length = reader.ReadUInt32();
	auto sequence = reader.ReadUInt32();
	auto window = reader.ReadUInt32();
	const idx_t longest = SMP_HEADER + NumericLimits<uint16_t>::Maximum();
	if (length < SMP_HEADER || length > longest || (flags != SMP_DATA && length != SMP_HEADER)) {
		throw TdsDisconnect("a frame of a wrong size");
	}
	if (flags == SMP_SYN) {
		Open(id, window);
		return;
	}
	auto entry = lanes.find(id);
	bool known = entry != lanes.end();
	switch (flags) {
	case SMP_ACK:
	case SMP_FIN:
		// may cross our own FIN
		if (known) {
			entry->second->OpenWindow(window);
			if (flags == SMP_FIN) {
				entry->second->End();
			}
		}
		return;
	case SMP_DATA: {
		packet.Resize(length - SMP_HEADER);
		channel.Read(packet.Data(), packet.Size());
		if (!known) {
			throw TdsDisconnect("data of an unknown MARS session");
		}
		if (packet.Size() < TDS_PACKET_HEADER || (idx_t(packet.Data()[2]) << 8 | packet.Data()[3]) != packet.Size()) {
			throw TdsDisconnect("a frame that is not one packet");
		}
		entry->second->CheckSequence(sequence);
		entry->second->OpenWindow(window);
		entry->second->Receive(packet.Data(), packet.Size());
		return;
	}
	default:
		throw TdsDisconnect("a frame of an unknown kind");
	}
}

void TdsConnection::Open(uint16_t id, uint32_t window) {
	for (auto entry = lanes.begin(); entry != lanes.end();) {
		if (entry->second->Closed()) {
			entry = lanes.erase(entry);
		} else {
			++entry;
		}
	}
	if (lanes.find(id) != lanes.end()) {
		throw TdsDisconnect("a MARS session opened twice");
	}
	if (lanes.size() >= MAX_MARS_SESSIONS) {
		throw TdsDisconnect("too many MARS sessions");
	}
	lanes[id] = make_uniq<TdsLane>(lane_context, id, true, window);
}

} // namespace door
} // namespace tsql
} // namespace duckdb
