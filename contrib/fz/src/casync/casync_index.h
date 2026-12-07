// SPDX-FileCopyrightText: 2014-present Godot Engine contributors (see AUTHORS.md)
// SPDX-FileCopyrightText: 2007-2014 Juan Linietsky, Ariel Manzur
// SPDX-FileCopyrightText: 2026 K. S. Ernest (iFire) Lee
// SPDX-License-Identifier: MIT
// casync's pure parts: SHA-512/256 chunk ids, desync's buzhash chunker and the caibx index. No zstd and no
// transport, so a tool that checks them against the hidama spec builds without FZ_BUILD_CASYNC.
#pragma once

#include <openssl/evp.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace fabric::casync {

#include "buzhash_table.inc"

constexpr int CHUNK_ID_BYTES = 32;
constexpr int CHUNK_MIN_BYTES = 16 * 1024;
constexpr int CHUNK_AVG_BYTES = 64 * 1024;
constexpr int CHUNK_MAX_BYTES = 256 * 1024;

using ChunkId = std::array<uint8_t, CHUNK_ID_BYTES>;
using Bytes = std::vector<uint8_t>;

struct CaibxChunk {
	ChunkId id;
	uint64_t start = 0;
	uint64_t size = 0;
};

struct Span {
	uint64_t start = 0;
	uint64_t size = 0;
};

inline constexpr uint64_t CA_FORMAT_INDEX = 0x96824d9c7b129ff9ULL;
inline constexpr uint64_t CA_FORMAT_TABLE = 0xe75b9e112f17417dULL;
inline constexpr uint64_t CA_FORMAT_TABLE_TAIL_MARKER = 0x4b4f050e5549ecd1ULL;
inline constexpr uint64_t CA_FORMAT_SHA512_256 = 0x2000000000000000ULL;
inline constexpr uint64_t CA_FORMAT_EXCLUDE_NODUMP = 0x8000000000000000ULL;
inline constexpr uint64_t CA_FORMAT_EXCLUDE_FILE = 0x1000000000000000ULL;
inline constexpr uint64_t CA_FORMAT_INDEX_SIZE = 48;
inline constexpr uint64_t CA_MAX_UINT64 = 0xFFFFFFFFFFFFFFFFULL;
inline constexpr int WINDOW = 48;

struct Cursor {
	const uint8_t *data;
	uint64_t size;
	uint64_t pos = 0;

	bool u64(uint64_t &r_value) {
		if (pos + 8 > size) {
			return false;
		}
		r_value = 0;
		for (int i = 0; i < 8; i++) {
			r_value |= uint64_t(data[pos + i]) << (i * 8);
		}
		pos += 8;
		return true;
	}

	bool bytes(uint8_t *r_dst, uint64_t p_n) {
		if (pos + p_n > size) {
			return false;
		}
		std::memcpy(r_dst, data + pos, p_n);
		pos += p_n;
		return true;
	}
};

inline void push_u64(Bytes &r_out, uint64_t p_v) {
	for (int b = 0; b < 8; b++) {
		r_out.push_back(uint8_t((p_v >> (b * 8)) & 0xFF));
	}
}

inline uint32_t rol32(uint32_t p_v, int p_s) {
	p_s &= 31;
	return p_s == 0 ? p_v : (p_v << p_s) | (p_v >> (32 - p_s));
}

inline ChunkId sha512_256(const uint8_t *p_data, uint64_t p_len) {
	// SHA-512/256 via FDB's OpenSSL (EVP), replacing the hand-rolled sha512_compress.
	ChunkId out{};
	unsigned int mdlen = 0;
	EVP_Digest(p_data, size_t(p_len), out.data(), &mdlen, EVP_sha512_256(), nullptr);
	return out;
}

inline std::string hex_from_id(const ChunkId &p_id) {
	static const char HEX[] = "0123456789abcdef";
	std::string out;
	for (uint8_t b : p_id) {
		out.push_back(HEX[(b >> 4) & 0x0F]);
		out.push_back(HEX[b & 0x0F]);
	}
	return out;
}

// The flags desync make writes; the index's address hashes them, so they must match byte for byte.
inline constexpr uint64_t CAIBX_FLAGS = CA_FORMAT_SHA512_256 | CA_FORMAT_EXCLUDE_NODUMP | CA_FORMAT_EXCLUDE_FILE;

inline uint32_t chunk_discriminator(int p_avg) {
	double denom = -1.42888852e-7 * double(p_avg) + 1.33237515;
	return uint32_t(double(p_avg) / denom);
}

inline bool chunk_boundary(uint32_t p_hash, uint32_t p_discriminator) {
	return p_discriminator != 0 && p_hash % p_discriminator == p_discriminator - 1;
}

// The length of the chunk at p_start, as desync's Chunker.Next cuts it (hidama Casync.lean cutLength): the
// hash is seeded over the window before the minimum, so a cut can fall exactly at the minimum.
inline uint64_t chunk_length(const Bytes &p_data, uint64_t p_start, uint64_t p_min, uint64_t p_max,
		uint32_t p_discriminator) {
	uint64_t remaining = p_data.size() - p_start;
	if (remaining <= p_min) {
		return remaining;
	}
	uint64_t limit = remaining < p_max ? remaining : p_max;
	uint32_t hash = 0;
	for (int index = 0; index < WINDOW; index++) {
		hash ^= rol32(kBuzhashTable[p_data[p_start + p_min - WINDOW + index]], WINDOW - index - 1);
	}
	if (chunk_boundary(hash, p_discriminator)) {
		return p_min;
	}
	for (uint64_t position = p_min; position < limit; position++) {
		hash = rol32(hash, 1) ^ rol32(kBuzhashTable[p_data[p_start + position - WINDOW]], WINDOW) ^
				kBuzhashTable[p_data[p_start + position]];
		if (chunk_boundary(hash, p_discriminator)) {
			return position + 1;
		}
	}
	return limit;
}

// Content-defined spans as desync cuts them. desync refuses a minimum below the window, and so does this:
// no spans.
inline std::vector<Span> chunk_spans(const Bytes &p_data, int p_min = CHUNK_MIN_BYTES, int p_avg = CHUNK_AVG_BYTES,
		int p_max = CHUNK_MAX_BYTES) {
	std::vector<Span> spans;
	if (p_min < WINDOW || p_max < p_min) {
		return spans;
	}
	uint32_t discriminator = chunk_discriminator(p_avg);
	for (uint64_t start = 0; start < p_data.size();) {
		uint64_t length = chunk_length(p_data, start, uint64_t(p_min), uint64_t(p_max), discriminator);
		spans.push_back({ start, length });
		start += length;
	}
	return spans;
}

inline Bytes write_caibx(const std::vector<CaibxChunk> &p_chunks, int p_min = CHUNK_MIN_BYTES, int p_avg = CHUNK_AVG_BYTES,
		int p_max = CHUNK_MAX_BYTES) {
	Bytes index;
	push_u64(index, CA_FORMAT_INDEX_SIZE);
	push_u64(index, CA_FORMAT_INDEX);
	push_u64(index, CAIBX_FLAGS);
	push_u64(index, uint64_t(p_min));
	push_u64(index, uint64_t(p_avg));
	push_u64(index, uint64_t(p_max));
	push_u64(index, CA_MAX_UINT64);
	push_u64(index, CA_FORMAT_TABLE);
	for (const CaibxChunk &c : p_chunks) {
		push_u64(index, c.start + c.size);
		index.insert(index.end(), c.id.begin(), c.id.end());
	}
	push_u64(index, 0);
	push_u64(index, 0);
	push_u64(index, CA_FORMAT_INDEX_SIZE);
	push_u64(index, 16 + uint64_t(p_chunks.size()) * 40 + 40);
	push_u64(index, CA_FORMAT_TABLE_TAIL_MARKER);
	return index;
}

inline bool parse_caibx(const Bytes &p_bytes, std::vector<CaibxChunk> &r_chunks, std::string &r_error) {
	r_chunks.clear();
	Cursor cur{ p_bytes.data(), p_bytes.size(), 0 };
	uint64_t index_size = 0;
	uint64_t index_type = 0;
	if (!cur.u64(index_size) || !cur.u64(index_type)) {
		r_error = "caibx too small for FormatIndex header";
		return false;
	}
	if (index_size != CA_FORMAT_INDEX_SIZE || index_type != CA_FORMAT_INDEX) {
		r_error = "not a caibx: FormatIndex header mismatch";
		return false;
	}
	uint64_t flags = 0;
	uint64_t size_min = 0;
	uint64_t size_avg = 0;
	uint64_t size_max = 0;
	if (!cur.u64(flags) || !cur.u64(size_min) || !cur.u64(size_avg) || !cur.u64(size_max)) {
		r_error = "caibx truncated inside FormatIndex body";
		return false;
	}
	if ((flags & CA_FORMAT_SHA512_256) == 0) {
		r_error = "caibx does not use SHA-512/256 chunk ids";
		return false;
	}
	uint64_t table_size = 0;
	uint64_t table_type = 0;
	if (!cur.u64(table_size) || !cur.u64(table_type) || table_size != CA_MAX_UINT64 ||
			table_type != CA_FORMAT_TABLE) {
		r_error = "FormatTable header mismatch";
		return false;
	}
	uint64_t last = 0;
	for (;;) {
		uint64_t end = 0;
		if (!cur.u64(end)) {
			r_error = "caibx truncated inside chunk table";
			return false;
		}
		if (end == 0) {
			break;
		}
		CaibxChunk c;
		if (!cur.bytes(c.id.data(), CHUNK_ID_BYTES)) {
			r_error = "caibx truncated inside chunk id";
			return false;
		}
		if (end <= last) {
			r_error = "chunk table offsets not increasing";
			return false;
		}
		c.start = last;
		c.size = end - last;
		if (c.size > size_max) {
			r_error = "chunk larger than the index's maximum";
			return false;
		}
		r_chunks.push_back(c);
		last = end;
	}
	uint64_t zero = 0;
	uint64_t index_offset = 0;
	uint64_t tail_size = 0;
	uint64_t marker = 0;
	if (!cur.u64(zero) || !cur.u64(index_offset) || !cur.u64(tail_size) || !cur.u64(marker)) {
		r_error = "caibx truncated inside tail";
		return false;
	}
	if (zero != 0 || marker != CA_FORMAT_TABLE_TAIL_MARKER) {
		r_error = "caibx tail mismatch";
		return false;
	}
	return true;
}

} // namespace fabric::casync
