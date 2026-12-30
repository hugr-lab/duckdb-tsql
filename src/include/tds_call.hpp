#pragma once

#include "tds_wire.hpp"
#include "tsql_variables.hpp"

#include "duckdb/parser/qualified_name.hpp"

namespace duckdb {
namespace tsql {
namespace door {

//! What some clients call instead of setting the packet's reset flag
constexpr const char *RESET_PROCEDURE = "sp_reset_connection";

//! What the text of a value takes beside the value itself
idx_t TdsTextSize(const Value &value);

struct TdsArgument {
	//! Without the @, empty when the client counts on the position
	string name;
	Value value;
	bool output = false;
	//! The client asks for the parameter's default
	bool is_default = false;
};

//! A call of a procedure with its parameters
struct TdsCall {
	//! As the client wrote it
	string procedure;
	vector<TdsArgument> arguments;
	//! What ReadName finds: sp_executesql for [sys].[SP_ExecuteSql];1, empty when it is none of the door's own
	string system_procedure;
	//! The other procedures, empty when what is written is no name
	QualifiedName name;

	void ReadName(const parser::TsqlGrammars &grammars);
	//! The name as the door writes it, when it is one of its own procedures
	static string SystemProcedure(const string &name);
	//! The calls of an RPC message. TdsError when they are damaged or use what is not supported. A few bytes may be a
	//! call, which takes many times more: `reserve` is told how much is needed in all, and may refuse it
	static vector<TdsCall> Parse(TdsReader &reader, const std::function<void(idx_t bytes)> &reserve);
};

using TdsValues = identifier_map_t<BoundParameterData>;

//! The values of a text's variables, from the call's arguments beginning with `first`
TdsValues BindTdsArguments(const vector<parser::TsqlVariable> &variables, const vector<TdsArgument> &arguments,
                           idx_t first);

} // namespace door
} // namespace tsql
} // namespace duckdb
