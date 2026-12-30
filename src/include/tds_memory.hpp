#pragma once

#include "duckdb/common/allocator.hpp"
#include "duckdb/common/atomic.hpp"
#include "duckdb/main/result_format.hpp"
#include "duckdb/storage/buffer/buffer_pool.hpp"
#include "duckdb/storage/buffer_manager.hpp"

#include "mssql_memory_hook.hpp"

namespace duckdb {
struct DBConfig;

namespace tsql {
namespace door {

//! DuckDB's allocator and the pool that memory_limit bounds. Does not keep the database open, and may outlive it.
//! A door, a DuckDB connection and a MARS session have one of their own over it, which knows what is held for them
struct TdsMemory : public mssql::MemoryHook {
	explicit TdsMemory(DBConfig &config);
	explicit TdsMemory(shared_ptr<TdsMemory> outer);
	TdsMemory(const TdsMemory &) = delete;
	TdsMemory &operator=(const TdsMemory &) = delete;

	const shared_ptr<TdsMemory> outer;
	const shared_ptr<Allocator> allocator;
	const shared_ptr<BufferPool> pool;
	//! `allocator` for DuckDB's own structures, vectors above all: what they take is counted as they take it, and never
	//! refused. They must not outlive this
	Allocator counted;

	//! `counted` for the buffers of mssql-extension's encoders, which must not outlive this either
	void *Allocate(size_t bytes) override;
	void Free(void *memory, size_t bytes) noexcept override;

	//! Tells the pool, and all levels
	void Count(int64_t size);
	//! For what the pool knows already
	void Hold(int64_t size);
	idx_t Held() const {
		return UnsafeNumericCast<idx_t>(MaxValue<int64_t>(held, 0));
	}

private:
	atomic<int64_t> held {0};
};

//! Bytes the pool counts for the door, under the tag EXTENSION, until this goes away
class TdsCharge {
public:
	TdsCharge() = default;
	explicit TdsCharge(shared_ptr<TdsMemory> memory);
	~TdsCharge();
	TdsCharge(TdsCharge &&other) noexcept;
	TdsCharge &operator=(TdsCharge &&other) noexcept;
	TdsCharge(const TdsCharge &) = delete;
	TdsCharge &operator=(const TdsCharge &) = delete;

public:
	idx_t Size() const {
		return size;
	}
	//! Never refused: for what is there already, and what an answer cannot go on without
	void Set(idx_t new_size);
	//! DuckDB evicts what it can for it. OutOfMemoryException when that is not enough
	void Reserve(BufferManager &buffers, idx_t new_size);

private:
	shared_ptr<TdsMemory> memory;
	idx_t size = 0;
};

//! Room for that many bytes in a buffer over `memory`. DuckDB may refuse it: OutOfMemoryException, and the buffer stays
void ReserveCounted(mssql::HookedBuffer &buffer, const shared_ptr<TdsMemory> &memory, BufferManager &buffers,
                    idx_t new_capacity);

//! Runs what allocates about that many bytes by `memory.counted`. DuckDB may refuse it before: OutOfMemoryException
void WithRoom(const shared_ptr<TdsMemory> &memory, BufferManager &buffers, idx_t bytes,
              const std::function<void()> &run);

//! Bytes of DuckDB's allocator that the pool counts
class TdsBuffer {
public:
	explicit TdsBuffer(shared_ptr<TdsMemory> memory);
	~TdsBuffer();
	TdsBuffer(TdsBuffer &&other) noexcept;
	TdsBuffer &operator=(TdsBuffer &&other) noexcept;
	TdsBuffer(const TdsBuffer &) = delete;
	TdsBuffer &operator=(const TdsBuffer &) = delete;

public:
	data_ptr_t Data() const {
		return data;
	}
	idx_t Size() const {
		return size;
	}
	idx_t Capacity() const {
		return capacity;
	}
	//! Keeps the memory
	void Clear() {
		size = 0;
	}
	//! Gives the memory back
	void Free();
	//! Room for that many bytes in all, never refused
	void Grow(idx_t new_capacity);
	//! The same, but DuckDB may refuse it: OutOfMemoryException
	void Reserve(BufferManager &buffers, idx_t new_capacity);
	//! What is new is not initialized
	void Resize(idx_t new_size);
	void Append(const_data_ptr_t bytes, idx_t count);
	//! Removes the first bytes
	void Drop(idx_t count);

private:
	void Allocate(idx_t new_capacity);

private:
	shared_ptr<TdsMemory> memory;
	TdsCharge charge;
	data_ptr_t data = nullptr;
	idx_t size = 0;
	idx_t capacity = 0;
};

//! DuckDB's chunks of rows, counted from here to the last byte of them that is encoded. DuckDB's own format allocates
//! them past the pool. The first `granted` bytes of a result are never refused: clients that do not read must not keep
//! the others from a SET or a short answer. A chunk beyond them that DuckDB has no room for ends the query.
//! A result that is kept whole is in DuckDB's buffers, and may go to disk
class TdsChunkFormat : public ChunkFormat {
public:
	TdsChunkFormat(shared_ptr<TdsMemory> memory, BufferManager &buffers, idx_t granted);

public:
	unique_ptr<ResultFormatGlobalState> InitGlobal(const ResultFormatContext &context) override;
	unique_ptr<ResultFormatLocalState> InitLocal(ResultFormatGlobalState &gstate) override;
	void AppendToUnit(ResultFormatGlobalState &gstate, ResultFormatLocalState &lstate, DataChunk &chunk) override;
	bool IsUnitFinished(ResultFormatLocalState &lstate) override;
	unique_ptr<ResultUnit> FinishUnit(ResultFormatGlobalState &gstate, ResultFormatLocalState &lstate) override;

private:
	shared_ptr<TdsMemory> memory;
	//! Used only while a query runs, whose connection keeps the database
	BufferManager &buffers;
	const idx_t granted;
};

} // namespace door
} // namespace tsql
} // namespace duckdb
