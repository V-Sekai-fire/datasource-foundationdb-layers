// proximity_differential.cpp -- the proximity-ownership rule (NetphysProximity.h): named cases, then 4096
// seeded vectors whose picks hash to the constant the page mirror (hidama-cube-sandbox
// net/proximity-gate.mjs) also asserts, so C++ and JavaScript pick the same owners. The hysteresis case is
// checked to discriminate: with hysteresis 0 the same inputs must flip the owner.
#include "fdbserver/netphys/NetphysProximity.h"

#include <cstdint>
#include <cstdio>
#include <vector>

using namespace netphys::proximity;

// expectedVectorHash of Hidama/Proximity.lean (the oracle); net/proximity-gate.mjs asserts it too.
static constexpr uint64_t PROXIMITY_VECTOR_HASH = 11717513244170473300ull;

static int g_fail = 0;
static void expectEq(const char* p_what, uint64_t p_got, uint64_t p_want) {
	bool ok = p_got == p_want;
	std::printf("  %-58s got=%llu want=%llu %s\n",
	            p_what,
	            (unsigned long long)p_got,
	            (unsigned long long)p_want,
	            ok ? "OK" : "FAIL <<<");
	g_fail += ok ? 0 : 1;
}

static Point metres(double p_x, double p_y, double p_z) {
	auto um = [](double p_m) { return (int64_t)(p_m * 1e6 + (p_m < 0 ? -0.5 : 0.5)); };
	return Point{ um(p_x), um(p_y), um(p_z) };
}

// The shared vector stream: a 64-bit LCG (Knuth MMIX constants). net/proximity-gate.mjs repeats it.
static uint64_t g_state = 1;
static uint64_t next() {
	g_state = g_state * 6364136223846793005ull + 1442695040888963407ull;
	return g_state >> 16;
}
static int64_t spread(uint64_t p_range) {
	return (int64_t)(next() % p_range) - (int64_t)(p_range / 2);
}

struct VectorRun {
	uint64_t hash, serverPicks, keptPicks;
};
// The seeded vectors from the start of the stream, under one radius and hysteresis.
static VectorRun runVectors(int p_radiusLevel, int p_hysteresisLevels) {
	g_state = 1;
	uint64_t hash = 14695981039346656037ull; // FNV-1a 64 over each pick's 4 little-endian bytes
	uint64_t serverPicks = 0, keptPicks = 0;
	for (int vector = 0; vector < 4096; vector++) {
		Point island{ spread(16000000), spread(4000000), spread(16000000) };
		std::vector<Presence> players;
		uint64_t count = next() % 5;
		for (uint32_t player = 1; player <= count; player++) {
			players.push_back(
			    { player,
			      Point{ island.x + spread(1200000), island.y + spread(1200000), island.z + spread(1200000) } });
		}
		uint32_t current = (uint32_t)(next() % 6);
		uint32_t holder = next() % 10 == 0 ? 9 : 0;
		uint32_t owner = pickOwner(island, players, current, holder, p_radiusLevel, p_hysteresisLevels);
		serverPicks += owner == 0;
		keptPicks += owner != 0 && owner == current;
		for (int b = 0; b < 4; b++) {
			hash = (hash ^ ((owner >> (8 * b)) & 0xff)) * 1099511628211ull;
		}
	}
	return VectorRun{ hash, serverPicks, keptPicks };
}

int main() {
	Point centre = metres(0.1, 0.1, 0.1);
	std::printf("proximity_differential\n");
	expectEq("a point shares all 64 levels with itself", sharedLevel(centre, centre), 64);
	expectEq("0.8 m away along x is level 44", sharedLevel(centre, metres(0.9, 0.1, 0.1)), 44);
	expectEq("the nearer of two players wins",
	         pickOwner(centre, { { 1, metres(0.9, 0.1, 0.1) }, { 2, metres(0.15, 0.1, 0.1) } }),
	         2);
	expectEq("nobody within the radius level: the server", pickOwner(centre, { { 1, metres(40, 0, 0) } }), 0);
	std::vector<Presence> close = { { 1, metres(0.5, 0.1, 0.1) }, { 2, metres(0.2, 0.1, 0.1) } };
	expectEq("the owner keeps it against one level deeper", pickOwner(centre, close, 1), 1);
	expectEq("control: with hysteresis 0 that challenger takes it", pickOwner(centre, close, 1, 0, RADIUS_LEVEL, 0), 2);
	expectEq("a much nearer player takes it",
	         pickOwner(centre, { { 1, metres(0.9, 0.1, 0.1) }, { 2, metres(0.1001, 0.1, 0.1) } }, 1),
	         2);
	Point same = metres(0.3, 0.1, 0.1);
	expectEq("an exact tie goes to the lower player id", pickOwner(centre, { { 3, same }, { 2, same } }), 2);
	expectEq("a holder pins the island", pickOwner(centre, { { 2, centre } }, 0, 7), 7);
	expectEq("an owner who left gives it back", pickOwner(centre, {}, 1), 0);

	VectorRun run = runVectors(RADIUS_LEVEL, HYSTERESIS_LEVELS);
	std::printf("  vectors: %llu server picks, %llu kept by the current owner\n",
	            (unsigned long long)run.serverPicks,
	            (unsigned long long)run.keptPicks);
	expectEq("seeded vectors hash (the page mirror asserts the same)", run.hash, PROXIMITY_VECTOR_HASH);
	expectEq("planted: hysteresis 0 changes the picks", runVectors(RADIUS_LEVEL, 0).hash != run.hash, 1);
	expectEq("planted: radius level 43 changes the picks",
	         runVectors(RADIUS_LEVEL - 1, HYSTERESIS_LEVELS).hash != run.hash,
	         1);
	std::printf("RESULT: %s\n", g_fail == 0 ? "PASS" : "FAIL");
	return g_fail == 0 ? 0 : 1;
}
