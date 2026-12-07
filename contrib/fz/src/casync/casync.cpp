// SPDX-FileCopyrightText: 2014-present Godot Engine contributors (see AUTHORS.md)
// SPDX-FileCopyrightText: 2007-2014 Juan Linietsky, Ariel Manzur
// SPDX-FileCopyrightText: 2026 K. S. Ernest (iFire) Lee
// SPDX-License-Identifier: MIT
#include "casync.h"

#include <zstd.h>

#include <cstring>


namespace fabric::casync {

namespace {

void put_u32(Bytes &r_out, uint32_t p_v) {
	for (int b = 0; b < 4; b++) {
		r_out.push_back(uint8_t((p_v >> (b * 8)) & 0xFF));
	}
}

uint32_t get_u32(const uint8_t *p_data) {
	return uint32_t(p_data[0]) | (uint32_t(p_data[1]) << 8) | (uint32_t(p_data[2]) << 16) |
			(uint32_t(p_data[3]) << 24);
}

} // namespace

Bytes compress_chunk(const uint8_t *p_data, uint64_t p_len) {
	size_t bound = ZSTD_compressBound(p_len);
	Bytes out(bound);
	size_t written = ZSTD_compress(out.data(), bound, p_data, p_len, 3);
	if (ZSTD_isError(written)) {
		return Bytes();
	}
	out.resize(written);
	return out;
}

bool decompress_and_verify(const Bytes &p_compressed, const ChunkId &p_expected, Bytes &r_out, std::string &r_error) {
	r_out.clear();
	if (p_compressed.empty()) {
		r_error = "compressed chunk is empty";
		return false;
	}
	const uint64_t cap = uint64_t(CHUNK_MAX_BYTES) * 16ULL;
	unsigned long long content = ZSTD_getFrameContentSize(p_compressed.data(), p_compressed.size());
	if (content == ZSTD_CONTENTSIZE_ERROR) {
		r_error = "zstd frame header invalid";
		return false;
	}
	if (content != ZSTD_CONTENTSIZE_UNKNOWN) {
		if (content > cap) {
			r_error = "zstd frame larger than the cap";
			return false;
		}
		r_out.resize(size_t(content));
		size_t n = ZSTD_decompress(r_out.data(), r_out.size(), p_compressed.data(), p_compressed.size());
		if (ZSTD_isError(n) || n != content) {
			r_out.clear();
			r_error = "zstd decompress failed";
			return false;
		}
	} else {
		ZSTD_DCtx *dctx = ZSTD_createDCtx();
		size_t block = ZSTD_DStreamOutSize();
		size_t total = 0;
		ZSTD_inBuffer in{ p_compressed.data(), p_compressed.size(), 0 };
		size_t ret = 1;
		while (in.pos < in.size && ret != 0) {
			if (total + block > cap) {
				ZSTD_freeDCtx(dctx);
				r_out.clear();
				r_error = "zstd stream larger than the cap";
				return false;
			}
			r_out.resize(total + block);
			ZSTD_outBuffer out{ r_out.data() + total, block, 0 };
			ret = ZSTD_decompressStream(dctx, &out, &in);
			if (ZSTD_isError(ret)) {
				ZSTD_freeDCtx(dctx);
				r_out.clear();
				r_error = "zstd stream decompress failed";
				return false;
			}
			total += out.pos;
		}
		ZSTD_freeDCtx(dctx);
		if (ret != 0) {
			r_out.clear();
			r_error = "zstd stream ended mid-frame";
			return false;
		}
		r_out.resize(total);
	}
	if (sha512_256(r_out.data(), r_out.size()) != p_expected) {
		r_out.clear();
		r_error = "chunk SHA-512/256 does not match its id";
		return false;
	}
	return true;
}

Bytes ChunkStore::put(const Bytes &p_data) {
	std::vector<CaibxChunk> table;
	for (const Span &s : chunk_spans(p_data)) {
		CaibxChunk c;
		c.id = sha512_256(p_data.data() + s.start, s.size);
		c.start = s.start;
		c.size = s.size;
		if (!has(c.id)) {
			chunks[c.id] = compress_chunk(p_data.data() + s.start, s.size);
		}
		table.push_back(c);
	}
	return write_caibx(table);
}

const Bytes *ChunkStore::get(const ChunkId &p_id) const {
	std::map<ChunkId, Bytes>::const_iterator it = chunks.find(p_id);
	return it == chunks.end() ? nullptr : &it->second;
}

bool assemble(const Bytes &p_caibx, const ChunkStore &p_store, Bytes &r_out, std::string &r_error) {
	r_out.clear();
	std::vector<CaibxChunk> table;
	if (!parse_caibx(p_caibx, table, r_error)) {
		return false;
	}
	uint64_t total = 0;
	for (const CaibxChunk &c : table) {
		total += c.size;
	}
	r_out.resize(total);
	for (const CaibxChunk &c : table) {
		const Bytes *compressed = p_store.get(c.id);
		if (compressed == nullptr) {
			r_out.clear();
			r_error = "chunk " + hex_from_id(c.id) + " missing from the store";
			return false;
		}
		Bytes plain;
		if (!decompress_and_verify(*compressed, c.id, plain, r_error)) {
			r_out.clear();
			return false;
		}
		if (plain.size() != c.size) {
			r_out.clear();
			r_error = "chunk size disagrees with the index";
			return false;
		}
		std::memcpy(r_out.data() + c.start, plain.data(), plain.size());
	}
	return true;
}

int serve(Transport &p_transport, const ChunkStore &p_store) {
	int answered = 0;
	for (const Packet &p : p_transport.drain(CH_ASSET)) {
		if (p.bytes.size() != 4 + CHUNK_ID_BYTES || get_u32(p.bytes.data()) != CHUNK_REQUEST) {
			continue;
		}
		ChunkId id;
		std::memcpy(id.data(), p.bytes.data() + 4, CHUNK_ID_BYTES);
		const Bytes *compressed = p_store.get(id);
		Bytes reply;
		put_u32(reply, compressed != nullptr ? CHUNK_REPLY : CHUNK_MISSING);
		reply.insert(reply.end(), id.begin(), id.end());
		if (compressed != nullptr) {
			reply.insert(reply.end(), compressed->begin(), compressed->end());
		}
		p_transport.send(p.peer, CH_ASSET, reply.data(), int(reply.size()));
		answered++;
	}
	return answered;
}

bool Fetch::begin(const Bytes &p_caibx, int p_peer, std::string &r_error) {
	index = p_caibx;
	peer = p_peer;
	asked.clear();
	error.clear();
	if (!parse_caibx(index, chunks, r_error)) {
		error = r_error;
		return false;
	}
	return true;
}

bool Fetch::poll(Transport &p_transport) {
	if (!error.empty()) {
		return true;
	}
	for (const Packet &p : p_transport.drain(CH_ASSET)) {
		if (p.bytes.size() < 4 + CHUNK_ID_BYTES) {
			continue;
		}
		uint32_t magic = get_u32(p.bytes.data());
		ChunkId id;
		std::memcpy(id.data(), p.bytes.data() + 4, CHUNK_ID_BYTES);
		if (magic == CHUNK_MISSING) {
			error = "peer lacks chunk " + hex_from_id(id);
			return true;
		}
		if (magic != CHUNK_REPLY) {
			continue;
		}
		Bytes compressed(p.bytes.begin() + 4 + CHUNK_ID_BYTES, p.bytes.end());
		Bytes plain;
		std::string why;
		if (!decompress_and_verify(compressed, id, plain, why)) {
			error = "chunk " + hex_from_id(id) + ": " + why;
			return true;
		}
		store.put_compressed(id, compressed);
	}
	bool complete = true;
	for (const CaibxChunk &c : chunks) {
		if (store.has(c.id)) {
			continue;
		}
		complete = false;
		if (asked.insert(c.id).second) {
			Bytes req;
			put_u32(req, CHUNK_REQUEST);
			req.insert(req.end(), c.id.begin(), c.id.end());
			p_transport.send(peer, CH_ASSET, req.data(), int(req.size()));
		}
	}
	return complete;
}

bool Fetch::result(Bytes &r_out) {
	std::string why;
	if (!assemble(index, store, r_out, why)) {
		error = why;
		return false;
	}
	return true;
}

} // namespace fabric::casync
