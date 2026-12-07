/*
 * NetphysProximity.h -- proximity ownership, the fast form of the Lean oracle
 * hidama-fdb/domain/spec/Hidama/Proximity.lean (hidama-netphysd). The oracle nests PositionalKey's
 * Morton → AABB converter over the whole Int64 µm cube (hair to solar system, no world box): seven
 * 30-bit levels, each cell the next level's scene. With power-of-two scenes that equals, bit for bit,
 * the per-axis leading zeros of the xor of the offset coordinates (the shared depth) and the 192-bit
 * interleaved key (the tie-break gap) used here. proximity_differential asserts the oracle's seeded-vector
 * hash, as the page mirror (hidama-cube-sandbox net/proximity.mjs) does.
 */
#pragma once

#include <cstdint>
#include <vector>

namespace netphys {
namespace proximity {

// Level 44: cells of 2^20 um (1.05 m). A player shallower than this never owns the island.
inline constexpr int RADIUS_LEVEL = 44;
// A challenger takes the island from its current owner only when this many levels deeper.
inline constexpr int HYSTERESIS_LEVELS = 2;

struct Point {
	int64_t x, y, z; // absolute micrometres (canonical frame)
};
struct Presence {
	uint32_t player;
	Point point;
};

inline uint64_t offset(int64_t p_coord) {
	return (uint64_t)p_coord ^ (1ull << 63);
}
inline int leadingZeros64(uint64_t p_value) {
	return p_value == 0 ? 64 : __builtin_clzll(p_value);
}

// Octree depth of the smallest cell holding both points; 64 for the same point.
inline int sharedLevel(const Point& p_a, const Point& p_b) {
	int x = leadingZeros64(offset(p_a.x) ^ offset(p_b.x));
	int y = leadingZeros64(offset(p_a.y) ^ offset(p_b.y));
	int z = leadingZeros64(offset(p_a.z) ^ offset(p_b.z));
	int level = x < y ? x : y;
	return z < level ? z : level;
}

// The 192-bit Morton key, x leading each triple (NetphysMorton.h order), as three big-endian words.
struct Key {
	uint64_t word[3];
};
inline Key mortonKey(const Point& p_point) {
	uint64_t axis[3] = { offset(p_point.x), offset(p_point.y), offset(p_point.z) };
	Key key{ { 0, 0, 0 } };
	int out = 0;
	for (int bit = 63; bit >= 0; bit--) {
		for (int a = 0; a < 3; a++, out++) {
			key.word[out / 64] |= ((axis[a] >> bit) & 1ull) << (63 - out % 64);
		}
	}
	return key;
}
inline bool keyLess(const Key& p_a, const Key& p_b) {
	for (int w = 0; w < 3; w++) {
		if (p_a.word[w] != p_b.word[w]) {
			return p_a.word[w] < p_b.word[w];
		}
	}
	return false;
}
// |a - b| over 192 bits.
inline Key keyDistance(const Key& p_a, const Key& p_b) {
	const Key& high = keyLess(p_a, p_b) ? p_b : p_a;
	const Key& low = keyLess(p_a, p_b) ? p_a : p_b;
	Key result{};
	uint64_t borrow = 0;
	for (int w = 2; w >= 0; w--) {
		uint64_t difference = high.word[w] - low.word[w] - borrow;
		borrow = (high.word[w] < low.word[w] || (high.word[w] == low.word[w] && borrow)) ? 1 : 0;
		result.word[w] = difference;
	}
	return result;
}

// One island's owner this pass; 0 is the server. A holder pins the island to itself.
inline uint32_t pickOwner(const Point& p_centre,
                          const std::vector<Presence>& p_players,
                          uint32_t p_current = 0,
                          uint32_t p_holder = 0,
                          int p_radiusLevel = RADIUS_LEVEL,
                          int p_hysteresisLevels = HYSTERESIS_LEVELS) {
	if (p_holder != 0) {
		return p_holder;
	}
	Key centreKey = mortonKey(p_centre);
	bool found = false;
	uint32_t bestPlayer = 0;
	int bestLevel = -1;
	Key bestDistance{};
	int currentLevel = -1;
	for (const Presence& presence : p_players) {
		int level = sharedLevel(p_centre, presence.point);
		if (presence.player == p_current && currentLevel < 0) {
			currentLevel = level;
		}
		if (level < p_radiusLevel) {
			continue;
		}
		Key distance = keyDistance(mortonKey(presence.point), centreKey);
		bool better = !found || level > bestLevel ||
		              (level == bestLevel && (keyLess(distance, bestDistance) ||
		                                      (!keyLess(bestDistance, distance) && presence.player < bestPlayer)));
		if (better) {
			found = true;
			bestPlayer = presence.player;
			bestLevel = level;
			bestDistance = distance;
		}
	}
	if (p_current != 0 && currentLevel >= p_radiusLevel &&
	    !(found && bestPlayer != p_current && bestLevel >= currentLevel + p_hysteresisLevels)) {
		return p_current;
	}
	return found ? bestPlayer : 0;
}

} // namespace proximity
} // namespace netphys
