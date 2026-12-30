#pragma once

#include "duckdb.hpp"

#include <functional>

namespace duckdb {
namespace tsql {
namespace door {

//! A thread with a stack as large as DuckDB expects: std::thread's 512 KB on macOS overflows on an expression far below
//! max_expression_depth, and an overflow takes the whole process
class TdsThread {
public:
	TdsThread();
	//! Throws std::system_error when the system has no thread to give
	explicit TdsThread(std::function<void()> work);
	//! The thread must have been joined
	~TdsThread();
	TdsThread(TdsThread &&other) noexcept;
	TdsThread &operator=(TdsThread &&other) noexcept;

public:
	bool Joinable() const {
		return handle != nullptr;
	}
	void Join();
	//! Does the work on such a thread and waits for it; what the work throws is thrown here
	static void Run(const std::function<void()> &work);

private:
	struct Handle;
	unique_ptr<Handle> handle;
};

} // namespace door
} // namespace tsql
} // namespace duckdb
