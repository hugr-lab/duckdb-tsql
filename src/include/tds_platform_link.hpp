#pragma once

#include "tds_ticket.hpp"

#include "duckdb.hpp"

namespace duckdb {
namespace tsql {
namespace door {

//! The database's platform, or null when there is none. An exception when what is registered speaks another version of
//! the contract: a door that ignored it would let its clients do anything
shared_ptr<TdsPlatform> FindTdsPlatform(DatabaseInstance &instance);

//! An exception when the platform does not let the door start
void AskDoorStarts(TdsPlatform &platform, const shared_ptr<TdsDoorControl> &door);
void TellDoorStopped(TdsPlatform &platform, const shared_ptr<TdsDoorControl> &door);
bool AskFollowsCertificates(TdsPlatform &platform);

//! A client's session of the platform. Lets nothing thrown through: a call that fails is a refusal
class TdsPlatformLink {
public:
	using log_t = std::function<void(const string &)>;

	//! With OPEN there is a link, with OTHER_GROUP a group. What the platform throws is a refusal
	static TdsSignIn Open(TdsPlatform &platform, const TdsPlatformLogin &login, log_t log,
	                      shared_ptr<TdsPlatformLink> &link, vector<string> &groups, string &why);
	//! Closes a session that nobody closed
	~TdsPlatformLink();
	TdsPlatformLink(const TdsPlatformLink &) = delete;
	TdsPlatformLink &operator=(const TdsPlatformLink &) = delete;

	static bool TakesTokens(TdsPlatform &platform);
	//! False when a client without a token cannot get one
	static bool TokenSource(TdsPlatform &platform, const string &login, TdsTokenSource &source, string &why);

public:
	//! Who signed in
	const string &Name() const {
		return name;
	}
	//! These three throw TdsDisconnect on a refusal
	void Bind(ClientContext &context);
	void BeginUse();
	void BeginInternal(ClientContext &context);

	void EndUse(const TdsUsed &used);
	//! `why`: for the client. What the platform throws is a refusal whose reason only the log has
	TdsAdmission Admit(const shared_ptr<TdsTicket> &ticket, std::chrono::milliseconds &again, string &why);
	void Leave(const shared_ptr<TdsTicket> &ticket);
	void BeginRun(ClientContext &context, const shared_ptr<TdsTicket> &ticket);
	void EndRun(ClientContext &context);
	void EndInternal(ClientContext &context);
	//! Which schema dbo is. False when the platform does not say
	bool DboSchema(ClientContext &context, const string &database, string &schema);
	bool Ended();
	//! `end`: what the door knows. A refusal of the platform before it goes first
	void Close(TdsSessionEnd end);
	//! Ends the session: the client is disconnected, and no request runs any more
	[[noreturn]] void Refuse(const string &what, const string &why);
	//! The same without the exception, from another thread
	void End(const string &why);

private:
	TdsPlatformLink(shared_ptr<TdsPlatformSession> session, log_t log);

private:
	const shared_ptr<TdsPlatformSession> session;
	const log_t log;
	string name;
	atomic<bool> refused {false};
	atomic<bool> closed {false};
};

//! While it lives the client's session is in use
class TdsPlatformUse {
public:
	//! `used` is told at the end
	TdsPlatformUse(const shared_ptr<TdsPlatformLink> &link_p, const TdsUsed &used_p) : link(link_p), used(used_p) {
		if (link) {
			link->BeginUse();
		}
	}
	~TdsPlatformUse() {
		if (link) {
			link->EndUse(used);
		}
	}
	TdsPlatformUse(const TdsPlatformUse &) = delete;
	TdsPlatformUse &operator=(const TdsPlatformUse &) = delete;

private:
	const shared_ptr<TdsPlatformLink> link;
	const TdsUsed &used;
};

//! While it lives, or until End, a statement of the request runs on the connection
class TdsPlatformRun {
public:
	//! Without a ticket there is nothing to tell
	TdsPlatformRun(const shared_ptr<TdsPlatformLink> &link_p, ClientContext &context_p,
	               const shared_ptr<TdsTicket> &ticket)
	    : link(ticket ? link_p : nullptr), context(context_p) {
		if (link) {
			link->BeginRun(context, ticket);
		}
	}
	~TdsPlatformRun() {
		End();
	}
	void End() {
		if (link) {
			link->EndRun(context);
			link.reset();
		}
	}
	TdsPlatformRun(const TdsPlatformRun &) = delete;
	TdsPlatformRun &operator=(const TdsPlatformRun &) = delete;

private:
	shared_ptr<TdsPlatformLink> link;
	ClientContext &context;
};

struct TdsDuckConnection;

//! While it lives, what runs on the connection is the door's own
class TdsInternal {
public:
	explicit TdsInternal(const TdsDuckConnection &duck);
	~TdsInternal();
	TdsInternal(const TdsInternal &) = delete;
	TdsInternal &operator=(const TdsInternal &) = delete;

private:
	const TdsDuckConnection &duck;
};

} // namespace door
} // namespace tsql
} // namespace duckdb
