#include "tds_memory.hpp"
#include "tds_value_size.hpp"

#include "duckdb/main/config.hpp"

#include <cstring>

namespace duckdb {
namespace tsql {
namespace door {

namespace {

//! What this thread allocates next is taken from this charge, which was reserved for it
optional_ptr<TdsCharge> &PrepaidOfThread() {
	thread_local optional_ptr<TdsCharge> prepaid;
	return prepaid;
}

struct Prepaid {
	explicit Prepaid(TdsCharge &charge) {
		PrepaidOfThread() = charge;
	}
	~Prepaid() {
		PrepaidOfThread() = nullptr;
	}
};

struct CountedData : public PrivateAllocatorData {
	explicit CountedData(TdsMemory &memory_p) : memory(memory_p) {
	}

	void Count(int64_t size) const {
		auto prepaid = PrepaidOfThread();
		if (prepaid && size > 0) {
			prepaid->Set(prepaid->Size() - MinValue<idx_t>(prepaid->Size(), UnsafeNumericCast<idx_t>(size)));
		}
		memory.Count(size);
	}

	//! Which has the allocator over this
	TdsMemory &memory;
};

data_ptr_t CountedAllocate(PrivateAllocatorData *data, idx_t size) {
	auto &counted = data->Cast<CountedData>();
	auto result = counted.memory.allocator->AllocateData(size);
	counted.Count(UnsafeNumericCast<int64_t>(size));
	return result;
}

void CountedFree(PrivateAllocatorData *data, data_ptr_t pointer, idx_t size) {
	auto &counted = data->Cast<CountedData>();
	counted.memory.allocator->FreeData(pointer, size);
	counted.Count(-UnsafeNumericCast<int64_t>(size));
}

data_ptr_t CountedReallocate(PrivateAllocatorData *data, data_ptr_t pointer, idx_t old_size, idx_t size) {
	auto &counted = data->Cast<CountedData>();
	auto result = counted.memory.allocator->ReallocateData(pointer, old_size, size);
	counted.Count(UnsafeNumericCast<int64_t>(size) - UnsafeNumericCast<int64_t>(old_size));
	return result;
}

} // namespace

TdsMemory::TdsMemory(DBConfig &config)
    : allocator(config.default_allocator), pool(config.buffer_pool),
      counted(CountedAllocate, CountedFree, CountedReallocate, make_uniq<CountedData>(*this)) {
}

TdsMemory::TdsMemory(shared_ptr<TdsMemory> outer_p)
    : outer(std::move(outer_p)), allocator(outer->allocator), pool(outer->pool),
      counted(CountedAllocate, CountedFree, CountedReallocate, make_uniq<CountedData>(*this)) {
}

void *TdsMemory::Allocate(size_t bytes) {
	return counted.AllocateData(bytes);
}

void TdsMemory::Free(void *memory, size_t bytes) noexcept {
	counted.FreeData(data_ptr_cast(memory), bytes);
}

void TdsMemory::Count(int64_t size) {
	pool->UpdateUsedMemory(MemoryTag::EXTENSION, size);
	Hold(size);
}

void TdsMemory::Hold(int64_t size) {
	held += size;
	for (optional_ptr<TdsMemory> level = outer.get(); level; level = level->outer.get()) {
		level->held += size;
	}
}

//===--------------------------------------------------------------------===//
// Charge
//===--------------------------------------------------------------------===//

TdsCharge::TdsCharge(shared_ptr<TdsMemory> memory_p) : memory(std::move(memory_p)) {
}

TdsCharge::~TdsCharge() {
	Set(0);
}

TdsCharge::TdsCharge(TdsCharge &&other) noexcept : memory(std::move(other.memory)), size(other.size) {
	other.size = 0;
}

TdsCharge &TdsCharge::operator=(TdsCharge &&other) noexcept {
	std::swap(memory, other.memory);
	std::swap(size, other.size);
	return *this;
}

void TdsCharge::Set(idx_t new_size) {
	if (new_size == size) {
		return;
	}
	memory->Count(UnsafeNumericCast<int64_t>(new_size) - UnsafeNumericCast<int64_t>(size));
	size = new_size;
}

void TdsCharge::Reserve(BufferManager &buffers, idx_t new_size) {
	if (new_size <= size) {
		Set(new_size);
		return;
	}
	buffers.ReserveMemory(new_size - size);
	memory->Hold(UnsafeNumericCast<int64_t>(new_size - size));
	size = new_size;
}

void ReserveCounted(mssql::HookedBuffer &buffer, const shared_ptr<TdsMemory> &memory, BufferManager &buffers,
                    idx_t new_capacity) {
	if (new_capacity <= buffer.capacity()) {
		return;
	}
	// the whole of it: the old bytes are there until they are copied
	WithRoom(memory, buffers, new_capacity, [&] { buffer.reserve(new_capacity); });
}

void WithRoom(const shared_ptr<TdsMemory> &memory, BufferManager &buffers, idx_t bytes,
              const std::function<void()> &run) {
	TdsCharge room(memory);
	room.Reserve(buffers, bytes);
	Prepaid paying(room);
	run();
}

//===--------------------------------------------------------------------===//
// Buffer
//===--------------------------------------------------------------------===//

TdsBuffer::TdsBuffer(shared_ptr<TdsMemory> memory_p) : memory(std::move(memory_p)), charge(memory) {
}

TdsBuffer::~TdsBuffer() {
	if (data) {
		memory->allocator->FreeData(data, capacity);
	}
}

//! The other one stays usable, and empty
TdsBuffer::TdsBuffer(TdsBuffer &&other) noexcept : TdsBuffer(other.memory) {
	*this = std::move(other);
}

TdsBuffer &TdsBuffer::operator=(TdsBuffer &&other) noexcept {
	std::swap(memory, other.memory);
	std::swap(charge, other.charge);
	std::swap(data, other.data);
	std::swap(size, other.size);
	std::swap(capacity, other.capacity);
	return *this;
}

void TdsBuffer::Free() {
	if (data) {
		memory->allocator->FreeData(data, capacity);
	}
	data = nullptr;
	size = 0;
	capacity = 0;
	charge.Set(0);
}

void TdsBuffer::Allocate(idx_t new_capacity) {
	data = data ? memory->allocator->ReallocateData(data, capacity, new_capacity)
	            : memory->allocator->AllocateData(new_capacity);
	capacity = new_capacity;
}

void TdsBuffer::Grow(idx_t new_capacity) {
	if (new_capacity > capacity) {
		charge.Set(new_capacity);
		Allocate(new_capacity);
	}
}

void TdsBuffer::Reserve(BufferManager &buffers, idx_t new_capacity) {
	if (new_capacity > capacity) {
		charge.Reserve(buffers, new_capacity);
		Allocate(new_capacity);
	}
}

void TdsBuffer::Resize(idx_t new_size) {
	Grow(new_size);
	size = new_size;
}

void TdsBuffer::Append(const_data_ptr_t bytes, idx_t count) {
	if (count == 0) {
		return;
	}
	if (count > capacity - size) {
		Grow(MaxValue<idx_t>(size + count, capacity * 2));
	}
	memcpy(data + size, bytes, count);
	size += count;
}

void TdsBuffer::Drop(idx_t count) {
	if (count == 0) {
		return;
	}
	size -= count;
	memmove(data, data + count, size);
}

//===--------------------------------------------------------------------===//
// Chunks
//===--------------------------------------------------------------------===//

namespace {

struct TdsChunkGlobalState : public ResultFormatGlobalState {
	//! Of the whole result, by all threads
	atomic<idx_t> bytes {0};
};

struct TdsChunkLocalState : public ResultFormatLocalState {
	unique_ptr<ResultUnit> unit;
};

} // namespace

TdsChunkFormat::TdsChunkFormat(shared_ptr<TdsMemory> memory_p, BufferManager &buffers_p, idx_t granted_p)
    : ChunkFormat(QueryResultMemoryType::BUFFER_MANAGED), memory(std::move(memory_p)), buffers(buffers_p),
      granted(granted_p) {
}

unique_ptr<ResultFormatGlobalState> TdsChunkFormat::InitGlobal(const ResultFormatContext &) {
	return make_uniq<TdsChunkGlobalState>();
}

unique_ptr<ResultFormatLocalState> TdsChunkFormat::InitLocal(ResultFormatGlobalState &) {
	return make_uniq<TdsChunkLocalState>();
}

void TdsChunkFormat::AppendToUnit(ResultFormatGlobalState &gstate, ResultFormatLocalState &lstate, DataChunk &chunk) {
	// not what the chunk takes: a value it holds once and repeats is copied for each row
	idx_t size = 0;
	for (auto &column : chunk.data) {
		size += TdsValueSize::OfCopy(column.GetType()).Sum(column, chunk.size());
	}
	// the copy counts itself and uses this up: other threads must not take the same room
	TdsCharge room(memory);
	if (gstate.Cast<TdsChunkGlobalState>().bytes.fetch_add(size) + size > granted) {
		// Evicts, or refuses. The strings of the copy take up to twice their size. Some room stays: when the pool is
		// full DuckDB runs nothing, not even a SET
		room.Reserve(buffers, size * 2 + granted);
	}
	Prepaid paying(room);
	auto copy = make_uniq<DataChunk>();
	copy->Initialize(memory->counted, chunk.GetTypes(), MaxValue<idx_t>(chunk.size(), 1));
	chunk.Copy(*copy, 0);
	lstate.Cast<TdsChunkLocalState>().unit = make_uniq<ChunkUnit>(std::move(copy));
}

bool TdsChunkFormat::IsUnitFinished(ResultFormatLocalState &lstate) {
	return lstate.Cast<TdsChunkLocalState>().unit != nullptr;
}

unique_ptr<ResultUnit> TdsChunkFormat::FinishUnit(ResultFormatGlobalState &, ResultFormatLocalState &lstate) {
	return std::move(lstate.Cast<TdsChunkLocalState>().unit);
}

} // namespace door
} // namespace tsql
} // namespace duckdb
