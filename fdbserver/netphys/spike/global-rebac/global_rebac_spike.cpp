// Spike: the ReBAC authority on space-wide store rows (space, relation, cube) against today's per-zone
// keys (tag, zone, gid). Same rebacApplyKeyed logic, two key functions. Measures: identical outcomes over
// a random op stream; a cube that changes island keeps its rows; key bytes; ns per apply.
#include "fdbserver/netphys/NetphysCore.h"
#include "fdbserver/netphys/StoreTuple.h"
#include "fdbserver/netphys/tools/MemTxn.h"

#include <chrono>
#include <cstdio>
#include <map>

using namespace netphys;

static constexpr uint64_t SPACE = 0x6d9a97d8fb51ull;
// A cube's stable id: the zone it was seeded in and its gid there. It never changes with the island.
static uint64_t cubeId(uint32_t p_birthZone, uint32_t p_gid) {
	return ((uint64_t)p_birthZone << 32) | p_gid;
}
static ByteString rowKey(uint8_t p_relation, uint64_t p_cube) {
	return store::packElements({ store::Element::makeInteger((store::StoreInteger)SPACE),
	                             store::Element::makeInteger(p_relation),
	                             store::Element::makeInteger((store::StoreInteger)p_cube) });
}

struct Op {
	uint32_t zone, gid, player;
	int action;
};

int main() {
	std::vector<Op> ops;
	uint64_t state = 1;
	auto next = [&] { return (state = state * 6364136223846793005ull + 1442695040888963407ull) >> 33; };
	for (int i = 0; i < 20000; i++) {
		ops.push_back({ 7, (uint32_t)(next() % 6 + 1), (uint32_t)(next() % 4 + 1), (int)(next() % 4) });
	}
	std::map<std::string, std::string> zoneStore, rowStore;
	int same = 0, committed = 0, denied = 0;
	double zoneNs = 0, rowNs = 0;
	for (const Op& op : ops) {
		auto t0 = std::chrono::steady_clock::now();
		MemTxn a{ &zoneStore, {} };
		int byZone = rebacApply(a, op.zone, op.gid, op.player, op.action).get();
		auto t1 = std::chrono::steady_clock::now();
		MemTxn b{ &rowStore, {} };
		uint64_t cube = cubeId(op.zone, op.gid);
		int byRow =
		    rebacApplyKeyed(b, [cube](uint8_t p_tag) { return rowKey(p_tag, cube); }, op.player, op.action).get();
		auto t2 = std::chrono::steady_clock::now();
		zoneNs += std::chrono::duration<double, std::nano>(t1 - t0).count();
		rowNs += std::chrono::duration<double, std::nano>(t2 - t1).count();
		same += byZone == byRow;
		committed += byRow == OUT_COMMITTED;
		denied += byRow == OUT_DENIED;
	}
	std::printf("| ops | identical outcomes | committed | denied |\n|---|---|---|---|\n| %zu | %d | %d | %d |\n\n",
	            ops.size(), same, committed, denied);

	// A cube grabbed in zone 7 whose island is now zone 8: a STATE from the holder, then a GRAB by another.
	std::map<std::string, std::string> zoneMove, rowMove;
	uint64_t cube = cubeId(7, 3);
	auto rows = [cube](uint8_t p_tag) { return rowKey(p_tag, cube); };
	{
		MemTxn a{ &zoneMove, {} };
		rebacApply(a, 7, 3, 1, ACTION_GRAB).get();
		MemTxn b{ &rowMove, {} };
		rebacApplyKeyed(b, rows, 1, ACTION_GRAB).get();
	}
	MemTxn a1{ &zoneMove, {} }, a2{ &zoneMove, {} };
	MemTxn b1{ &rowMove, {} }, b2{ &rowMove, {} };
	int zoneState = rebacApply(a1, 8, 3, 1, ACTION_STATE).get();
	int zoneSteal = rebacApply(a2, 8, 3, 2, ACTION_GRAB).get();
	int rowState = rebacApplyKeyed(b1, rows, 1, ACTION_STATE).get();
	int rowSteal = rebacApplyKeyed(b2, rows, 2, ACTION_GRAB).get();
	auto name = [](int p_out) { return p_out == OUT_COMMITTED ? "COMMITTED" : p_out == OUT_DENIED ? "DENIED" : "OTHER"; };
	std::printf("| after the cube moves from zone 7 to zone 8 | holder's STATE | another player's GRAB |\n|---|---|---|\n");
	std::printf("| per-zone keys | %s | %s |\n| space-wide rows | %s | %s |\n\n", name(zoneState), name(zoneSteal),
	            name(rowState), name(rowSteal));

	std::printf("| key | bytes | ns per apply (MemTxn, desk) |\n|---|---|---|\n");
	std::printf("| (tag, zone, gid) | %zu | %.0f |\n| (space, relation, cube) tuple | %zu | %.0f |\n",
	            detail::authKey(9, 7, 3).size(), zoneNs / ops.size(), rowKey(9, cube).size(), rowNs / ops.size());
	bool pass = same == (int)ops.size() && zoneSteal == OUT_COMMITTED && rowState == OUT_COMMITTED &&
	            rowSteal == OUT_DENIED;
	std::printf("\nRESULT: %s\n", pass ? "PASS" : "FAIL");
	return pass ? 0 : 1;
}
