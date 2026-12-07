/*
 * NetphysSilent.h — when a sleeping island is silent (flow-free).
 *
 * An island whose cubes all sleep (the guest's frame counts none awake), with no hold, no pending op, no late
 * joiner to catch up and no staged retry, is silent: it ticks once a second, which renews its lease (TTL 3 s) and
 * commits only its digest, and sends nothing but its heartbeat. Anything else ticks at the active period.
 * tools/silent_island_proof.cpp checks the rule.
 */
#ifndef FDBSERVER_NETPHYS_NETPHYSSILENT_H
#define FDBSERVER_NETPHYS_NETPHYSSILENT_H
#pragma once

#include <cstdint>

namespace netphys {
namespace silent {

inline constexpr uint64_t SILENT_TICK_PERIOD_US = 1000000;

struct IslandState {
	uint64_t simTicks = 0; // ticks stepped so far; before the first there is no frame to read
	int lastAwake = 0; // the last frame's awake count
	bool holds = false;
	bool pendingOps = false;
	bool forceBroadcast = false;
	bool retryStaged = false;
};

inline bool isSilent(IslandState const& p_island) {
	return p_island.simTicks > 0 && p_island.lastAwake == 0 && !p_island.holds && !p_island.pendingOps &&
	       !p_island.forceBroadcast && !p_island.retryStaged;
}

inline uint64_t tickPeriodUs(IslandState const& p_island, uint64_t p_activePeriodUs) {
	return isSilent(p_island) ? SILENT_TICK_PERIOD_US : p_activePeriodUs;
}

} // namespace silent
} // namespace netphys

#endif
