#include "tds_platform_link.hpp"

#include "tds_session.hpp"

#include "duckdb/main/extension_manager.hpp"

namespace duckdb {
namespace tsql {
namespace door {

shared_ptr<TdsPlatform> FindTdsPlatform(DatabaseInstance &instance) {
	string why;
	auto registry = TdsPlatformRegistry::Reach(instance.GetObjectCache(), why);
	if (!registry) {
		throw InvalidInputException("tsql: %s", why);
	}
	return registry->Platform();
}

namespace {

//! What the platform throws all the same must not pass as a consent
bool Ask(const std::function<bool()> &call, string &why) {
	try {
		return call();
	} catch (std::exception &ex) {
		why = ErrorData(ex).RawMessage();
	} catch (...) {
		why = "an unknown exception";
	}
	return false;
}

void Tell(const std::function<void()> &call) {
	string why;
	Ask(
	    [&] {
		    call();
		    return true;
	    },
	    why);
}

} // namespace

void AskDoorStarts(TdsPlatform &platform, const shared_ptr<TdsDoorControl> &door) {
	string why;
	if (!Ask([&] { return platform.DoorStarts(door, why); }, why)) {
		throw InvalidInputException("tsql_serve: the platform does not let the door start%s",
		                            why.empty() ? string() : ": " + why);
	}
}

void TellDoorStopped(TdsPlatform &platform, const shared_ptr<TdsDoorControl> &door) {
	string why;
	Ask(
	    [&] {
		    platform.DoorStopped(door);
		    return true;
	    },
	    why);
}

bool AskFollowsCertificates(TdsPlatform &platform) {
	string why;
	return Ask([&] { return platform.FollowsCertificates(); }, why);
}

TdsPlatformLink::TdsPlatformLink(shared_ptr<TdsPlatformSession> session_p, log_t log_p)
    : session(std::move(session_p)), log(std::move(log_p)) {
}

TdsPlatformLink::~TdsPlatformLink() {
	Close(TdsSessionEnd::LOGIN);
}

TdsSignIn TdsPlatformLink::Open(TdsPlatform &platform, const TdsPlatformLogin &login, log_t log,
                                shared_ptr<TdsPlatformLink> &link, vector<string> &groups, string &why) {
	shared_ptr<TdsPlatformSession> session;
	auto result = TdsSignIn::REFUSED;
	bool answered = Ask(
	    [&] {
		    result = platform.Open(login, session, groups, why);
		    return true;
	    },
	    why);
	if (session) {
		// from here on it is closed, whatever comes
		link = shared_ptr<TdsPlatformLink>(new TdsPlatformLink(std::move(session), std::move(log)));
	}
	if (answered && result != TdsSignIn::OPEN) {
		link.reset();
		switch (result) {
		case TdsSignIn::BUSY:
		case TdsSignIn::NO_ROOM:
			return result;
		case TdsSignIn::OTHER_GROUP:
			return groups.empty() ? TdsSignIn::REFUSED : result;
		default:
			return TdsSignIn::REFUSED;
		}
	}
	if (answered && !link) {
		why = "it opened no session";
	}
	if (!answered || !link ||
	    !Ask(
	        [&] {
		        link->name = link->session->Name();
		        return true;
	        },
	        why)) {
		link.reset();
		return TdsSignIn::REFUSED;
	}
	return TdsSignIn::OPEN;
}

bool TdsPlatformLink::TakesTokens(TdsPlatform &platform) {
	string why;
	return Ask([&] { return platform.TakesTokens(); }, why);
}

bool TdsPlatformLink::TokenSource(TdsPlatform &platform, const string &login, TdsTokenSource &source, string &why) {
	if (!Ask([&] { return platform.TokenSource(login, source, why); }, why)) {
		return false;
	}
	if (source.authority.empty() || source.resource.empty()) {
		// a driver takes neither for an answer
		why = "it named no authority or no resource";
		return false;
	}
	return true;
}

void TdsPlatformLink::Refuse(const string &what, const string &why) {
	auto text = "the platform refused " + what + ": " + why;
	End(text);
	throw TdsDisconnect(text);
}

void TdsPlatformLink::End(const string &why) {
	if (!refused.exchange(true)) {
		log(why);
	}
}

void TdsPlatformLink::Bind(ClientContext &context) {
	string why;
	if (!Ask([&] { return session->Bind(context, why); }, why)) {
		Refuse("a connection", why);
	}
}

void TdsPlatformLink::BeginUse() {
	string why = "it refused before";
	if (refused || !Ask([&] { return session->BeginUse(why); }, why)) {
		Refuse("a request", why);
	}
}

void TdsPlatformLink::EndUse(const TdsUsed &used) {
	Tell([&] { session->EndUse(used); });
}

TdsAdmission TdsPlatformLink::Admit(const shared_ptr<TdsTicket> &ticket, std::chrono::milliseconds &again,
                                    string &why) {
	auto result = TdsAdmission::REFUSED;
	string thrown;
	bool answered = Ask(
	    [&] {
		    result = session->Admit(ticket, again, why);
		    return true;
	    },
	    thrown);
	if (!answered) {
		why.clear();
		log("the platform failed to admit a request: " + thrown);
		return TdsAdmission::REFUSED;
	}
	return result;
}

void TdsPlatformLink::Leave(const shared_ptr<TdsTicket> &ticket) {
	Tell([&] { session->Leave(ticket); });
}

void TdsPlatformLink::BeginRun(ClientContext &context, const shared_ptr<TdsTicket> &ticket) {
	Tell([&] { session->BeginRun(context, ticket); });
}

void TdsPlatformLink::EndRun(ClientContext &context) {
	Tell([&] { session->EndRun(context); });
}

void TdsPlatformLink::BeginInternal(ClientContext &context) {
	string why;
	if (!Ask([&] { return session->BeginInternal(context, why); }, why)) {
		Refuse("a statement of the door", why);
	}
}

void TdsPlatformLink::EndInternal(ClientContext &context) {
	Tell([&] { session->EndInternal(context); });
}

bool TdsPlatformLink::DboSchema(ClientContext &context, const string &database, string &schema) {
	string why;
	return Ask([&] { return session->DboSchema(context, database, schema); }, why) && !schema.empty();
}

bool TdsPlatformLink::Ended() {
	if (refused) {
		return true;
	}
	string why;
	bool lives = Ask([&] { return !session->Ended(why); }, why);
	if (!lives && !refused.exchange(true)) {
		log("the platform ended the session: " + why);
	}
	return !lives;
}

void TdsPlatformLink::Close(TdsSessionEnd end) {
	if (closed.exchange(true)) {
		return;
	}
	Tell([&] { session->Close(refused ? TdsSessionEnd::PLATFORM : end); });
}

TdsInternal::TdsInternal(const TdsDuckConnection &duck_p) : duck(duck_p) {
	if (duck.platform) {
		duck.platform->BeginInternal(duck.Context());
	}
}

TdsInternal::~TdsInternal() {
	if (duck.platform) {
		duck.platform->EndInternal(duck.Context());
	}
}

} // namespace door
} // namespace tsql
} // namespace duckdb
