#pragma once

#include "duckdb.hpp"
#include "duckdb/main/extension.hpp"

namespace duckdb {

//! The library of DuckDB's release has these functions built in
class CoreFunctionsExtension : public Extension {
public:
	void Load(ExtensionLoader &loader) override {
	}
	std::string Name() override {
		return "core_functions";
	}
};

} // namespace duckdb
