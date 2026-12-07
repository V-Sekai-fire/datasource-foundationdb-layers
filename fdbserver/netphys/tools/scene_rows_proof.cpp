// scene_rows_proof.cpp — the scene_place rows (NetphysScene.h) read back as an island's places.
//
// The seed's rows for two zones go into an in-memory store; readScene must return each zone's places,
// exactly and in gid order, and nothing of the other zone. Planted, each must give no scene: no
// `schema` row, a gid past the zone's count, and a position column of the wrong type.
#include "fdbserver/netphys/NetphysScene.h"
#include "fdbserver/netphys/tools/MemTxn.h"

#include <cstdio>
#include <map>
#include <string>
#include <vector>

using netphys::scene::Place;
using Store = std::map<std::string, std::string>;

static void put(Store& r_store, netphys::store::Row const& p_row) {
	r_store[netphys::store::rowKey(p_row)] = netphys::store::rowValue(p_row);
}

static std::vector<Place> places(uint32_t p_zone, uint32_t p_count) {
	std::vector<Place> out;
	for (uint32_t gid = 1; gid <= p_count; gid++) {
		Place place;
		place.gid = gid;
		place.micrometres[0] = -3990000 + 525000 * (int64_t)(gid % 8) - (int64_t)p_zone;
		place.micrometres[1] = 105000;
		place.micrometres[2] = -3990000 + 525000 * (int64_t)(gid / 8);
		place.quat[0] = gid % 2 ? 1.0 : 0.0;
		place.quat[3] = gid % 2 ? 0.0 : 1.0;
		out.push_back(place);
	}
	return out;
}

static Store seeded() {
	Store store;
	put(store, netphys::scene::schemaRow());
	for (Place const& place : places(7777, 64)) {
		put(store, netphys::scene::placeRow(7777, place));
	}
	for (Place const& place : places(7778, 3)) {
		put(store, netphys::scene::placeRow(7778, place));
	}
	return store;
}

static std::vector<Place> read(Store& r_store, uint32_t p_zone) {
	MemTxn txn(&r_store);
	return netphys::scene::readScene(txn, p_zone).get();
}

static bool same(std::vector<Place> const& p_a, std::vector<Place> const& p_b) {
	if (p_a.size() != p_b.size()) {
		return false;
	}
	for (size_t index = 0; index < p_a.size(); index++) {
		Place const& a = p_a[index];
		Place const& b = p_b[index];
		bool equal = a.gid == b.gid;
		for (int axis = 0; axis < 3; axis++) {
			equal = equal && a.micrometres[axis] == b.micrometres[axis];
		}
		for (int component = 0; component < 4; component++) {
			equal = equal && a.quat[component] == b.quat[component];
		}
		if (!equal) {
			return false;
		}
	}
	return true;
}

int main() {
	int failures = 0;
	auto check = [&](char const* p_name, bool p_pass) {
		std::printf("%s %s\n", p_pass ? "PASS" : "FAIL", p_name);
		failures += p_pass ? 0 : 1;
	};

	Store store = seeded();
	check("zone 7777 reads its 64 places, exactly, in gid order", same(read(store, 7777), places(7777, 64)));
	check("zone 7778 reads its own 3 places only", same(read(store, 7778), places(7778, 3)));
	check("a zone with no rows has no scene", read(store, 7779).empty());

	Store noSchema = seeded();
	noSchema.erase(netphys::store::rowKey(netphys::scene::schemaRow()));
	check("planted: no schema row gives no scene", read(noSchema, 7777).empty());

	Store farGid = seeded();
	Place stray = places(7777, 1)[0];
	stray.gid = 99;
	put(farGid, netphys::scene::placeRow(7777, stray));
	check("planted: a gid past the zone's count gives no scene", read(farGid, 7777).empty());

	Store wrongType = seeded();
	netphys::store::Row row = netphys::scene::placeRow(7777, places(7777, 1)[0]);
	row.value[0] = netphys::store::Element::makeDouble(netphys::scene::doubleBits(1.5));
	put(wrongType, row);
	check("planted: a position of the wrong type gives no scene", read(wrongType, 7777).empty());

	std::printf("RESULT: %s\n", failures == 0 ? "PASS" : "FAIL");
	return failures == 0 ? 0 : 1;
}
