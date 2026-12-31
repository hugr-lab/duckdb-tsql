#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <process.h>
#else
#include <pthread.h>
#endif

#include "tds_thread.hpp"

#include <exception>
#include <system_error>

#if defined(__MINGW32__) && defined(__GLIBCXX__)
#include <cxxabi.h>
#endif

#ifdef _WIN32
#include "duckdb/common/windows_undefs.hpp"
#endif

namespace duckdb {
namespace tsql {
namespace door {

namespace {

using Work = std::function<void()>;

//! For DuckDB's planner at the default max_expression_depth. Reserved, not used: pages are taken as the stack grows
constexpr idx_t STACK_SIZE = 16ULL << 20;

#if defined(__MINGW32__) && defined(__GLIBCXX__)
void DestroyNothing(void *) {
}

//! MinGW cleans up a leaving thread in the order of registration: the destructors of thread_local objects have to be
//! registered before anything uses a thread_local, or they run on memory that is already freed
__attribute__((constructor(101))) void RegisterThreadDestructorsFirst() {
	abi::__cxa_thread_atexit(DestroyNothing, nullptr, nullptr);
}
#endif

void RunWork(void *argument) {
	unique_ptr<Work> work(static_cast<Work *>(argument));
	(*work)();
}

#ifdef _WIN32
unsigned __stdcall ThreadMain(void *argument) {
	RunWork(argument);
	return 0;
}
#else
void *ThreadMain(void *argument) {
	RunWork(argument);
	return nullptr;
}
#endif

} // namespace

struct TdsThread::Handle {
#ifdef _WIN32
	HANDLE native;
#else
	pthread_t native;
#endif
};

TdsThread::TdsThread() = default;
TdsThread::TdsThread(TdsThread &&other) noexcept = default;

TdsThread::TdsThread(Work work) {
	auto created = make_uniq<Handle>();
	auto argument = make_uniq<Work>(std::move(work));
#ifdef _WIN32
	auto native = _beginthreadex(nullptr, static_cast<unsigned>(STACK_SIZE), ThreadMain, argument.get(),
	                             STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
	if (native == 0) {
		throw std::system_error(std::make_error_code(std::errc::resource_unavailable_try_again));
	}
	created->native = reinterpret_cast<HANDLE>(native);
#else
	pthread_attr_t attributes;
	int error = pthread_attr_init(&attributes);
	if (error == 0) {
		error = pthread_attr_setstacksize(&attributes, STACK_SIZE);
		if (error == 0) {
			error = pthread_create(&created->native, &attributes, ThreadMain, argument.get());
		}
		pthread_attr_destroy(&attributes);
	}
	if (error != 0) {
		throw std::system_error(error, std::generic_category());
	}
#endif
	argument.release(); // NOLINT: the thread's now
	handle = std::move(created);
}

TdsThread &TdsThread::operator=(TdsThread &&other) noexcept {
	D_ASSERT(!Joinable());
	handle = std::move(other.handle);
	return *this;
}

TdsThread::~TdsThread() {
	D_ASSERT(!Joinable());
}

void TdsThread::Join() {
#ifdef _WIN32
	WaitForSingleObject(handle->native, INFINITE);
	CloseHandle(handle->native);
#else
	auto error = pthread_join(handle->native, nullptr);
	D_ASSERT(error == 0);
	(void)error;
#endif
	handle.reset();
}

void TdsThread::Run(const Work &work) {
	std::exception_ptr error;
	TdsThread thread([&] {
		try {
			work();
		} catch (...) { // NOLINT: thrown again by the thread that waits
			error = std::current_exception();
		}
	});
	thread.Join();
	if (error) {
		std::rethrow_exception(error);
	}
}

} // namespace door
} // namespace tsql
} // namespace duckdb
