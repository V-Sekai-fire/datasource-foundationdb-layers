/*
 * NetphysScene.h — an island's start world as store rows (flow-free).
 *
 * A scene is data: the users of a smart object's interaction, placed (interactor-avbd-guest
 * lean/Cube/Uses.lean, the smart-object USE rule). The seed writes one `scene_place` row per cube of an
 * island, key (zone, gid), value (x, y, z absolute micrometres, qw, qx, qy, qz), in relation
 * PLACE_RELATION of the cube sandbox's space, with its `schema` row. netphysd reads a zone's rows and
 * starts the island with RESET then one PLACE per row in ONE input buffer (netphysd_main.cpp
 * sceneResetOps; the engine applies PLACE only after a RESET in the same buffer). It holds no layout of
 * its own; a zone with no rows keeps the guest's default world.
 */
#ifndef FDBSERVER_NETPHYS_NETPHYSSCENE_H
#define FDBSERVER_NETPHYS_NETPHYSSCENE_H
#pragma once

#include "fdbserver/netphys/RelEngine.h"
#include "fdbserver/netphys/StoreCatalog.h"

#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

namespace netphys {
namespace scene {

inline constexpr uint64_t SPACE = 1; // the cube sandbox
inline constexpr store::StoreInteger PLACE_RELATION = 1;
// The engine's input holds 256 ops; one is the RESET.
inline constexpr size_t MAX_PLACES = 255;

struct Place {
	uint32_t gid = 0;
	int64_t micrometres[3] = { 0, 0, 0 };
	double quat[4] = { 1, 0, 0, 0 }; // w, x, y, z
};

inline const store::Layout& placeLayout() {
	using store::TypeFamily;
	using store::utf8Of;
	static const store::Layout layout{ utf8Of("scene_place"),
		                               { { utf8Of("zone"), TypeFamily::Integer },
		                                 { utf8Of("gid"), TypeFamily::Integer } },
		                               { { utf8Of("x_um"), TypeFamily::Integer },
		                                 { utf8Of("y_um"), TypeFamily::Integer },
		                                 { utf8Of("z_um"), TypeFamily::Integer },
		                                 { utf8Of("qw"), TypeFamily::Double },
		                                 { utf8Of("qx"), TypeFamily::Double },
		                                 { utf8Of("qy"), TypeFamily::Double },
		                                 { utf8Of("qz"), TypeFamily::Double } } };
	return layout;
}

inline store::Row schemaRow() {
	store::Row row;
	row.space = SPACE;
	row.relation = store::SCHEMA_RELATION;
	row.key = { store::Element::makeInteger(PLACE_RELATION), store::Element::makeInteger(0) };
	row.value = store::layoutValues(placeLayout());
	return row;
}

inline uint64_t doubleBits(double p_value) {
	uint64_t bits;
	std::memcpy(&bits, &p_value, sizeof bits);
	return bits;
}

inline double bitsDouble(uint64_t p_bits) {
	double value;
	std::memcpy(&value, &p_bits, sizeof value);
	return value;
}

inline store::Row placeRow(uint32_t p_zone, Place const& p_place) {
	using store::Element;
	store::Row row;
	row.space = SPACE;
	row.relation = PLACE_RELATION;
	row.key = { Element::makeInteger(p_zone), Element::makeInteger(p_place.gid) };
	for (int64_t axis : p_place.micrometres) {
		row.value.push_back(Element::makeInteger(axis));
	}
	for (double component : p_place.quat) {
		row.value.push_back(Element::makeDouble(doubleBits(component)));
	}
	return row;
}

// The key prefix of one zone's rows: (space, relation, zone).
inline std::string zonePrefix(uint32_t p_zone) {
	using store::Element;
	return store::packElements({ Element::makeInteger((store::StoreInteger)SPACE),
	                             Element::makeInteger(PLACE_RELATION),
	                             Element::makeInteger(p_zone) });
}

inline std::vector<uint8_t> bytesOf(ByteString const& p_text) {
	return std::vector<uint8_t>(p_text.begin(), p_text.end());
}

// The zone's places in gid order, decoded against the `schema` row read from the store. A row that does
// not conform, a gid outside 1..rows, or more than MAX_PLACES rows gives no scene.
template <class Txn>
typename Txn::template Result<std::vector<Place>> readScene(Txn& p_txn, uint32_t p_zone) {
	store::Row schema = schemaRow();
	std::optional<ByteString> schemaValue = co_await p_txn.get(ByteView(store::rowKey(schema)));
	std::optional<store::Catalog> catalog;
	if (schemaValue.has_value()) {
		catalog = store::addSchemaRow(store::Catalog(), bytesOf(store::rowKey(schema)), bytesOf(*schemaValue));
	}
	if (!catalog.has_value()) {
		co_return std::vector<Place>{};
	}
	std::string prefix = zonePrefix(p_zone);
	RangeResult rows = co_await p_txn.getRange(ByteView(prefix), ByteView(releng::strinc(prefix)), (int)MAX_PLACES + 1);
	if (rows.size() > MAX_PLACES) {
		co_return std::vector<Place>{};
	}
	std::vector<Place> places;
	for (KeyValue const& entry : rows) {
		std::optional<store::Row> row = store::decodeRow(*catalog, bytesOf(entry.key), bytesOf(entry.value));
		if (!row.has_value() || row->key[1].integer < 1 || row->key[1].integer > (store::StoreInteger)rows.size()) {
			co_return std::vector<Place>{};
		}
		Place place;
		place.gid = (uint32_t)row->key[1].integer;
		for (int axis = 0; axis < 3; axis++) {
			place.micrometres[axis] = (int64_t)row->value[axis].integer;
		}
		for (int component = 0; component < 4; component++) {
			place.quat[component] = bitsDouble(row->value[3 + component].doubleBits);
		}
		places.push_back(place);
	}
	co_return places;
}

} // namespace scene
} // namespace netphys

#endif
