// fdbserver/netphys/NetphysServerGauges.h — netphysd's per-minute server gauges as one OTLP ScopeMetrics record.
//
// Pure: no clock, no I/O. The caller passes monotonic microseconds and wall-clock nanoseconds, so the proof
// drives a fixed clock. Only server numbers go in a record: no address, id or text of a player.
#pragma once

#include <cstdint>
#include <cstring>
#include <string>

namespace netphys {

struct GaugeStatistic {
	uint64_t count = 0;
	uint64_t totalUs = 0;
	uint64_t maxUs = 0;

	void add(uint64_t p_us) {
		count++;
		totalUs += p_us;
		if (p_us > maxUs) {
			maxUs = p_us;
		}
	}
	double meanMs() const { return count == 0 ? 0.0 : (double)totalUs / (double)count / 1000.0; }
	double maxMs() const { return (double)maxUs / 1000.0; }
};

struct ServerGaugeSummary {
	double ticksPerSecond = 0.0;
	double stepMeanMs = 0.0;
	double stepMaxMs = 0.0;
	double commitWaitMeanMs = 0.0;
	double commitWaitMaxMs = 0.0;
	int64_t awakeCubes = 0;
	int64_t sessions = 0;
	uint64_t startUnixNano = 0;
	uint64_t endUnixNano = 0;
};

// Every island's ticks pool into one window, so with several islands the tick rate is their sum.
class ServerGaugeWindow {
public:
	void begin(uint64_t p_nowUs, uint64_t p_nowUnixNano) {
		startUs = p_nowUs;
		startUnixNano = p_nowUnixNano;
		step = GaugeStatistic{};
		commitWait = GaugeStatistic{};
	}
	void recordStep(uint64_t p_us) { step.add(p_us); }
	void recordCommitWait(uint64_t p_us) { commitWait.add(p_us); }
	bool due(uint64_t p_nowUs, uint64_t p_periodUs) const { return p_nowUs - startUs >= p_periodUs; }

	ServerGaugeSummary close(uint64_t p_nowUs, uint64_t p_nowUnixNano, int64_t p_awakeCubes, int64_t p_sessions) {
		ServerGaugeSummary summary;
		uint64_t elapsedUs = p_nowUs - startUs;
		summary.ticksPerSecond = elapsedUs == 0 ? 0.0 : (double)step.count * 1e6 / (double)elapsedUs;
		summary.stepMeanMs = step.meanMs();
		summary.stepMaxMs = step.maxMs();
		summary.commitWaitMeanMs = commitWait.meanMs();
		summary.commitWaitMaxMs = commitWait.maxMs();
		summary.awakeCubes = p_awakeCubes;
		summary.sessions = p_sessions;
		summary.startUnixNano = startUnixNano;
		summary.endUnixNano = p_nowUnixNano;
		begin(p_nowUs, p_nowUnixNano);
		return summary;
	}

private:
	uint64_t startUs = 0;
	uint64_t startUnixNano = 0;
	GaugeStatistic step;
	GaugeStatistic commitWait;
};

namespace server_gauges_detail {

inline void putVarint(std::string& p_out, uint64_t p_value) {
	while (p_value >= 0x80) {
		p_out.push_back((char)((p_value & 0x7f) | 0x80));
		p_value >>= 7;
	}
	p_out.push_back((char)p_value);
}
inline void putFixed64(std::string& p_out, uint32_t p_field, uint64_t p_value) {
	putVarint(p_out, ((uint64_t)p_field << 3) | 1);
	for (int byte = 0; byte < 8; byte++) {
		p_out.push_back((char)((p_value >> (8 * byte)) & 0xff));
	}
}
inline void putBytes(std::string& p_out, uint32_t p_field, std::string const& p_bytes) {
	putVarint(p_out, ((uint64_t)p_field << 3) | 2);
	putVarint(p_out, p_bytes.size());
	p_out += p_bytes;
}

// Field numbers from opentelemetry-proto metrics.proto: Metric name 1, unit 3, gauge 5; Gauge data_points 1;
// NumberDataPoint start_time_unix_nano 2, time_unix_nano 3, as_double 4, as_int 6 (all fixed 64-bit).
inline std::string gaugeMetric(char const* p_name,
                               char const* p_unit,
                               ServerGaugeSummary const& p_summary,
                               bool p_isInteger,
                               double p_double,
                               int64_t p_integer) {
	std::string point;
	putFixed64(point, 2, p_summary.startUnixNano);
	putFixed64(point, 3, p_summary.endUnixNano);
	if (p_isInteger) {
		putFixed64(point, 6, (uint64_t)p_integer);
	} else {
		uint64_t bits;
		std::memcpy(&bits, &p_double, sizeof bits);
		putFixed64(point, 4, bits);
	}
	std::string gauge;
	putBytes(gauge, 1, point);
	std::string metric;
	putBytes(metric, 1, p_name);
	putBytes(metric, 3, p_unit);
	putBytes(metric, 5, gauge);
	return metric;
}

} // namespace server_gauges_detail

// One ScopeMetrics message (scope 1, metrics 2). The poster wraps it in a ResourceMetrics with the resource.
inline std::string encodeServerGaugeRecord(ServerGaugeSummary const& p_summary) {
	using namespace server_gauges_detail;
	std::string scope;
	putBytes(scope, 1, "netphysd");
	std::string record;
	putBytes(record, 1, scope);
	putBytes(record, 2, gaugeMetric("netphysd.tick_rate", "1/s", p_summary, false, p_summary.ticksPerSecond, 0));
	putBytes(record, 2, gaugeMetric("netphysd.step_ms.mean", "ms", p_summary, false, p_summary.stepMeanMs, 0));
	putBytes(record, 2, gaugeMetric("netphysd.step_ms.max", "ms", p_summary, false, p_summary.stepMaxMs, 0));
	putBytes(
	    record, 2, gaugeMetric("netphysd.commit_wait_ms.mean", "ms", p_summary, false, p_summary.commitWaitMeanMs, 0));
	putBytes(
	    record, 2, gaugeMetric("netphysd.commit_wait_ms.max", "ms", p_summary, false, p_summary.commitWaitMaxMs, 0));
	putBytes(record, 2, gaugeMetric("netphysd.awake_cubes", "{cube}", p_summary, true, 0.0, p_summary.awakeCubes));
	putBytes(record, 2, gaugeMetric("netphysd.sessions", "{session}", p_summary, true, 0.0, p_summary.sessions));
	return record;
}

// The record file's framing: a 4-byte little-endian length, then the record.
inline std::string frameRecord(std::string const& p_record) {
	std::string framed;
	uint32_t length = (uint32_t)p_record.size();
	for (int byte = 0; byte < 4; byte++) {
		framed.push_back((char)((length >> (8 * byte)) & 0xff));
	}
	return framed + p_record;
}

} // namespace netphys
