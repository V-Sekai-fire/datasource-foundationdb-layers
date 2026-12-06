/*
 * flowrv_kanren_differential - a guest ELF run as its ahead-of-time microKanren rules (FlowRVKanren.h)
 * against the same ELF on FlowRV, every tick bit-identical: the output frame, the registers, fcsr and the
 * instruction count. The op stream: a GRAB hold sample on cube 1, a PUSH every 8 ticks, a THROW, a RESET.
 *
 *   flowrv_kanren_differential <guest.elf> gate [ticks]       same rules twice, then the run must match
 *   flowrv_kanren_differential <guest.elf> control [ticks]    each planted translator defect must diverge
 */
#include "fdbserver/netphys/FlowRVKanren.h"
#include "fdbserver/netphys/netphys_hand_track.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>

namespace {

struct Io final : netphys::IIoDriver {
	uint64_t clock = 0;
	uint64_t now_us() override { return clock += 1000; }
	void entropy_feed(const uint8_t*, size_t) override {}
	void random_fill(uint8_t* bytes, size_t count) override {
		for (size_t i = 0; i < count; i++)
			bytes[i] = (uint8_t)i;
	}
	size_t udp_poll(uint32_t*, uint16_t*, uint8_t*, size_t) override { return 0; }
	void udp_send(uint32_t, uint16_t, const uint8_t*, size_t) override {}
};

constexpr uint32_t INPUT_MAGIC = 0x3149504Eu; // "NPI1"
constexpr int GRAB_TICK = 10, THROW_TICK = 150, RESET_TICK = 250;

std::vector<uint8_t> opsForTick(int tick) {
	std::vector<uint8_t> input(8, 0);
	std::memcpy(&input[0], &INPUT_MAGIC, 4);
	auto addOp = [&](uint32_t code, uint32_t gid) -> uint8_t* {
		uint32_t count;
		std::memcpy(&count, &input[4], 4);
		count++;
		std::memcpy(&input[4], &count, 4);
		size_t at = input.size();
		input.resize(at + 64, 0);
		std::memcpy(&input[at], &code, 4);
		std::memcpy(&input[at + 4], &gid, 4);
		return &input[at + 8];
	};
	if (tick >= GRAB_TICK && tick < THROW_TICK && (tick - GRAB_TICK) % 8 == 0) {
		NetphysMotionSample sample = {};
		sample.positionMicrometres[0] = -525000 + (tick - GRAB_TICK) * 10000;
		sample.positionMicrometres[1] = 1000000;
		sample.positionMicrometres[2] = 525000;
		sample.velocityCodes[0] = (int16_t)(10000.0 / 500000 * 32767);
		netphys_hold_sample_write(addOp(NETPHYS_WORLD_OP_HOLD_SAMPLE, 1),
		                          tick == GRAB_TICK ? NETPHYS_HOLD_SAMPLE_GRAB : NETPHYS_HOLD_SAMPLE_PUSH,
		                          &sample);
	}
	if (tick == THROW_TICK)
		addOp(1, 1);
	if (tick == RESET_TICK)
		addOp(2, 0);
	return input;
}

struct Engine {
	netphys::FlowRV machine;
	netphys::kanren::KanrenWorld world;
	bool kanren = false;
	Io io;
	double milliseconds = 0;
	std::vector<uint8_t> frame;

	bool start(std::vector<uint8_t> const& elf) {
		if (!machine.loadElf(elf))
			return false;
		machine.begin(io);
		return true;
	}
	netphys::FlowRV::RunR tick() {
		auto begin = std::chrono::steady_clock::now();
		netphys::FlowRV::RunR result =
		    kanren ? world.runSlice(machine, io, 4000000000ull) : machine.runSlice(io, 4000000000ull);
		milliseconds += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count();
		frame.assign(machine.tickOutLen, 0);
		if (result == netphys::FlowRV::R_TICK)
			machine.readGuest(machine.tickOutPtr, frame.data(), frame.size());
		return result;
	}
	void resume(int tick) {
		std::vector<uint8_t> input = opsForTick(tick);
		machine.writeGuest(machine.tickInPtr, input.data(), input.size());
		machine.resumeTick((int64_t)input.size());
	}
};

// The first tick where the two engines differ, or -1 when every tick matches.
int compare(std::vector<uint8_t> const& elf, std::string const& rules, int ticks, bool report) {
	Engine reference, translated;
	translated.kanren = true;
	if (!reference.start(elf) || !translated.start(elf) || !translated.world.load(rules)) {
		std::printf("FAIL: the guest or its rules did not load\n");
		return 0;
	}
	uint64_t referenceInstructions = 0;
	for (int tick = 0; tick < ticks; tick++) {
		uint64_t before = reference.machine.instrs;
		netphys::FlowRV::RunR referenceResult = reference.tick(), translatedResult = translated.tick();
		referenceInstructions += reference.machine.instrs - before;
		bool same = referenceResult == translatedResult && reference.frame == translated.frame &&
		            std::memcmp(reference.machine.x, translated.machine.x, sizeof reference.machine.x) == 0 &&
		            std::memcmp(reference.machine.fpr, translated.machine.fpr, sizeof reference.machine.fpr) == 0 &&
		            reference.machine.fcsr == translated.machine.fcsr &&
		            reference.machine.instrs == translated.machine.instrs;
		if (!same || referenceResult != netphys::FlowRV::R_TICK) {
			if (report) {
				std::printf(
				    "tick %d: FlowRV %d, rules %d (missing rule at pc %llx), frames %s, instructions %llu/%llu\n",
				    tick,
				    (int)referenceResult,
				    (int)translatedResult,
				    (unsigned long long)translated.world.missingPc,
				    reference.frame == translated.frame ? "equal" : "differ",
				    (unsigned long long)reference.machine.instrs,
				    (unsigned long long)translated.machine.instrs);
			}
			return same ? -1 : tick;
		}
		reference.resume(tick);
		translated.resume(tick);
	}
	if (report) {
		double perTickReference = reference.milliseconds / ticks, perTickTranslated = translated.milliseconds / ticks;
		std::printf("ticks %d, %llu instructions per tick, %llu gates per tick (k = %.2f)\n",
		            ticks,
		            (unsigned long long)(referenceInstructions / ticks),
		            (unsigned long long)(translated.world.gates / ticks),
		            (double)translated.world.gates / (double)referenceInstructions);
		std::printf("ms per tick: FlowRV %.3f, rules %.3f; rules %.1f M gates/s\n",
		            perTickReference,
		            perTickTranslated,
		            translated.world.gates / (translated.milliseconds * 1000.0));
	}
	return -1;
}

} // namespace

int main(int argc, char** argv) {
	if (argc < 3) {
		std::fprintf(stderr, "usage: %s <guest.elf> gate|control [ticks]\n", argv[0]);
		return 2;
	}
	std::ifstream file(argv[1], std::ios::binary);
	std::vector<uint8_t> elf((std::istreambuf_iterator<char>(file)), {});
	std::string mode = argv[2];
	int ticks = argc > 3 ? std::atoi(argv[3]) : 300;
	if (mode == "gate") {
		std::string rules = netphys::kanren::translateElf(elf), again = netphys::kanren::translateElf(elf);
		if (rules.empty() || rules != again) {
			std::printf("RESULT: FAIL the same ELF gave different rule sets\n");
			return 1;
		}
		uint32_t count;
		std::memcpy(&count, rules.data(), 4);
		std::printf("rules: %u blocks, %zu bytes, the same twice\n", count, rules.size());
		int diverged = compare(elf, rules, ticks, true);
		std::printf(diverged < 0 ? "RESULT: PASS %d ticks bit-identical\n" : "RESULT: FAIL diverged at tick %d\n",
		            diverged < 0 ? ticks : diverged);
		return diverged < 0 ? 0 : 1;
	}
	if (mode == "control") {
		struct Plant {
			char const* name;
			netphys::kanren::TranslateOptions options;
		};
		Plant plants[] = { { "swapped branch targets", { true, false } }, { "ADD as SUB", { false, true } } };
		bool caught = true;
		for (Plant const& plant : plants) {
			int diverged = compare(elf, netphys::kanren::translateElf(elf, plant.options), ticks, false);
			std::printf("planted %s: %s\n", plant.name, diverged >= 0 ? "diverged (caught)" : "NOT caught");
			caught = caught && diverged >= 0;
		}
		std::printf(caught ? "RESULT: PASS every planted defect diverged\n"
		                   : "RESULT: FAIL a planted defect ran clean\n");
		return caught ? 0 : 1;
	}
	return 2;
}
