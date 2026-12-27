#include "tds_scrypt.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/numeric_utils.hpp"

#include <openssl/crypto.h>
#include <openssl/evp.h>

namespace duckdb {
namespace tsql {
namespace door {

namespace {

//! The words of one Salsa20 block
constexpr idx_t WORDS = 16;

uint32_t Rotate(uint32_t value, int count) {
	return (value << count) | (value >> (32 - count));
}

void Quarter(uint32_t &a, uint32_t &b, uint32_t &c, uint32_t &d) {
	b ^= Rotate(a + d, 7);
	c ^= Rotate(b + a, 9);
	d ^= Rotate(c + b, 13);
	a ^= Rotate(d + c, 18);
}

void Salsa8(uint32_t *block) {
	uint32_t x[WORDS];
	memcpy(x, block, sizeof(x));
	for (idx_t round = 0; round < 8; round += 2) {
		Quarter(x[0], x[4], x[8], x[12]);
		Quarter(x[5], x[9], x[13], x[1]);
		Quarter(x[10], x[14], x[2], x[6]);
		Quarter(x[15], x[3], x[7], x[11]);
		Quarter(x[0], x[1], x[2], x[3]);
		Quarter(x[5], x[6], x[7], x[4]);
		Quarter(x[10], x[11], x[8], x[9]);
		Quarter(x[15], x[12], x[13], x[14]);
	}
	for (idx_t i = 0; i < WORDS; i++) {
		block[i] += x[i];
	}
}

void BlockMix(const uint32_t *in, uint32_t *out, idx_t r) {
	uint32_t x[WORDS];
	memcpy(x, in + (2 * r - 1) * WORDS, sizeof(x));
	for (idx_t i = 0; i < 2 * r; i++) {
		for (idx_t word = 0; word < WORDS; word++) {
			x[word] ^= in[i * WORDS + word];
		}
		Salsa8(x);
		// the even ones first, then the odd ones
		memcpy(out + (i / 2 + (i % 2) * r) * WORDS, x, sizeof(x));
	}
}

//! `table` has room for n blocks, `x` and `mixed` for one
void Mix(data_ptr_t block, const TdsScryptCost &cost, uint32_t *table, uint32_t *x, uint32_t *mixed) {
	const idx_t words = 2 * cost.r * WORDS;
	for (idx_t i = 0; i < words; i++) {
		auto bytes = block + i * 4;
		table[i] = uint32_t(bytes[0]) | uint32_t(bytes[1]) << 8 | uint32_t(bytes[2]) << 16 | uint32_t(bytes[3]) << 24;
	}
	for (idx_t i = 1; i < cost.n; i++) {
		BlockMix(table + (i - 1) * words, table + i * words, cost.r);
	}
	BlockMix(table + (cost.n - 1) * words, x, cost.r);
	for (idx_t i = 0; i < cost.n; i++) {
		// the low bits are enough: n is a power of two, and far below 2^32
		auto chosen = table + (x[words - WORDS] & (cost.n - 1)) * words;
		for (idx_t word = 0; word < words; word++) {
			mixed[word] = x[word] ^ chosen[word];
		}
		BlockMix(mixed, x, cost.r);
	}
	for (idx_t i = 0; i < words; i++) {
		for (idx_t byte = 0; byte < 4; byte++) {
			block[i * 4 + byte] = static_cast<uint8_t>(x[i] >> (8 * byte));
		}
	}
}

void Pbkdf2(const string &password, const_data_ptr_t salt, idx_t salt_size, data_ptr_t out, idx_t size) {
	if (PKCS5_PBKDF2_HMAC(password.data(), NumericCast<int>(password.size()), salt, NumericCast<int>(salt_size), 1,
	                      EVP_sha256(), NumericCast<int>(size), out) != 1) {
		throw IOException("tsql_login: scrypt failed");
	}
}

} // namespace

idx_t TdsScryptCost::Memory() const {
	return 128 * r * (n + p + 2);
}

string TdsScrypt(const string &password, const string &salt, const TdsScryptCost &cost, idx_t size,
                 Allocator &allocator) {
	const idx_t block = 128 * cost.r;
	auto memory = allocator.Allocate(cost.Memory());
	struct Wiped {
		AllocatedData &memory;
		~Wiped() {
			// made of the password
			OPENSSL_cleanse(memory.get(), memory.GetSize());
		}
	} wiped {memory};
	auto table = reinterpret_cast<uint32_t *>(memory.get()); // NOLINT: an allocation is aligned for any type
	auto x = table + cost.n * block / 4;
	auto mixed = x + block / 4;
	auto blocks = data_ptr_cast(mixed + block / 4);
	Pbkdf2(password, const_data_ptr_cast(salt.data()), salt.size(), blocks, cost.p * block);
	for (idx_t i = 0; i < cost.p; i++) {
		Mix(blocks + i * block, cost, table, x, mixed);
	}
	string hash(size, '\0');
	Pbkdf2(password, blocks, cost.p * block, data_ptr_cast(&hash[0]), size);
	return hash;
}

} // namespace door
} // namespace tsql
} // namespace duckdb
