// silent_island_proof.cpp — when a sleeping island goes silent (NetphysSilent.h).
//
// A resting island that has stepped is silent and ticks once a second; a hold, a pending op, a late joiner, a
// staged retry, an awake cube or no step yet each keep it at the active period. Planted: a rule that forgets the
// hold, and one that forgets the staged retry, must each get a case wrong.
#include "fdbserver/netphys/NetphysSilent.h"

#include <cstdio>
#include <functional>
#include <vector>

using netphys::silent::IslandState;

struct Case {
	char const* name;
	IslandState state;
	bool silent;
};

static IslandState resting() {
	IslandState state;
	state.simTicks = 40;
	return state;
}

static std::vector<Case> cases() {
	std::vector<Case> out;
	out.push_back({ "resting island", resting(), true });
	IslandState state = resting();
	state.simTicks = 0;
	out.push_back({ "no step yet", state, false });
	state = resting();
	state.lastAwake = 1;
	out.push_back({ "one cube awake", state, false });
	state = resting();
	state.holds = true;
	out.push_back({ "a held cube", state, false });
	state = resting();
	state.pendingOps = true;
	out.push_back({ "a pending op", state, false });
	state = resting();
	state.forceBroadcast = true;
	out.push_back({ "a late joiner", state, false });
	state = resting();
	state.retryStaged = true;
	out.push_back({ "a staged retry", state, false });
	return out;
}

static int wrong(std::function<bool(IslandState const&)> const& p_rule) {
	int count = 0;
	for (Case const& entry : cases()) {
		count += p_rule(entry.state) != entry.silent ? 1 : 0;
	}
	return count;
}

int main() {
	int failures = 0;
	for (Case const& entry : cases()) {
		bool silent = netphys::silent::isSilent(entry.state);
		uint64_t period = netphys::silent::tickPeriodUs(entry.state, 15625);
		bool pass =
		    silent == entry.silent && period == (entry.silent ? netphys::silent::SILENT_TICK_PERIOD_US : 15625u);
		std::printf("%s %s: %s, period %llu us\n",
		            pass ? "PASS" : "FAIL",
		            entry.name,
		            silent ? "silent" : "ticking",
		            (unsigned long long)period);
		failures += pass ? 0 : 1;
	}
	auto forgetsHold = [](IslandState const& p_state) {
		IslandState state = p_state;
		state.holds = false;
		return netphys::silent::isSilent(state);
	};
	auto forgetsRetry = [](IslandState const& p_state) {
		IslandState state = p_state;
		state.retryStaged = false;
		return netphys::silent::isSilent(state);
	};
	int holdWrong = wrong(forgetsHold);
	int retryWrong = wrong(forgetsRetry);
	std::printf(
	    "%s planted: a rule that forgets the hold gets %d case(s) wrong\n", holdWrong > 0 ? "PASS" : "FAIL", holdWrong);
	std::printf("%s planted: a rule that forgets the staged retry gets %d case(s) wrong\n",
	            retryWrong > 0 ? "PASS" : "FAIL",
	            retryWrong);
	failures += (holdWrong > 0 ? 0 : 1) + (retryWrong > 0 ? 0 : 1);
	std::printf("RESULT: %s\n", failures == 0 ? "PASS" : "FAIL");
	return failures == 0 ? 0 : 1;
}
