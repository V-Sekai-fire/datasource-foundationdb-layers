// server_gauges_proof — a minute of known ticks on a fixed clock gives the expected gauges in a valid record.
//
//   server_gauges_proof check [body-file]  aggregate, encode, decode strictly, compare; post through REBAC
//                                          to a loopback stub, which must receive the body byte for byte
//   server_gauges_proof control            a planted aggregation that drops the step max must be caught, and
//                                          a node with no may_read grant must not connect at all
//
// The decoder accepts only the field numbers and wire types of opentelemetry-proto's ScopeMetrics, so a
// record that the collector would misread fails here.
#include "fdbserver/netphys/NetphysMetricsPost.h"
#include "fdbserver/netphys/NetphysServerGauges.h"
#include "fdbserver/netphys/tools/MemTxn.h"

#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <netinet/in.h>
#include <thread>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

namespace {

constexpr uint64_t START_US = 1000000;
constexpr uint64_t START_UNIX_NANO = 1796000000000000000ull;
constexpr uint64_t MINUTE_US = 60000000;
constexpr uint64_t TICKS = 3840; // 64 Hz for 60 s

struct Reader {
	std::string const& bytes;
	size_t at;
	size_t end;
	bool ok = true;

	bool more() const { return ok && at < end; }
	uint64_t varint() {
		uint64_t value = 0;
		for (int shift = 0; shift < 64; shift += 7) {
			if (at >= end) {
				ok = false;
				return 0;
			}
			uint8_t byte = (uint8_t)bytes[at++];
			value |= (uint64_t)(byte & 0x7f) << shift;
			if (!(byte & 0x80)) {
				return value;
			}
		}
		ok = false;
		return 0;
	}
	uint64_t fixed64() {
		if (end - at < 8) {
			ok = false;
			return 0;
		}
		uint64_t value = 0;
		for (int byte = 0; byte < 8; byte++) {
			value |= (uint64_t)(uint8_t)bytes[at + byte] << (8 * byte);
		}
		at += 8;
		return value;
	}
	Reader sub() {
		uint64_t length = varint();
		if (!ok || length > end - at) {
			ok = false;
			return Reader{ bytes, at, at };
		}
		Reader inner{ bytes, at, at + length };
		at += length;
		return inner;
	}
};

struct DecodedPoint {
	bool isInteger = false;
	double doubleValue = 0.0;
	int64_t integerValue = 0;
	uint64_t startUnixNano = 0;
	uint64_t endUnixNano = 0;
	std::string unit;
};

// Returns false on any unknown field, wrong wire type or cut-short length.
bool decodeRecord(std::string const& p_record, std::string& p_scope, std::map<std::string, DecodedPoint>& p_points) {
	Reader record{ p_record, 0, p_record.size() };
	while (record.more()) {
		uint64_t tag = record.varint();
		switch (tag) {
		case (1 << 3) | 2: {
			Reader scope = record.sub();
			while (scope.more()) {
				if (scope.varint() != ((1 << 3) | 2))
					return false;
				Reader name = scope.sub();
				p_scope.assign(p_record, name.at, name.end - name.at);
			}
			if (!scope.ok)
				return false;
			break;
		}
		case (2 << 3) | 2: {
			Reader metric = record.sub();
			std::string name;
			DecodedPoint point;
			int pointCount = 0;
			while (metric.more()) {
				uint64_t metricTag = metric.varint();
				switch (metricTag) {
				case (1 << 3) | 2: {
					Reader text = metric.sub();
					name.assign(p_record, text.at, text.end - text.at);
					break;
				}
				case (3 << 3) | 2: {
					Reader text = metric.sub();
					point.unit.assign(p_record, text.at, text.end - text.at);
					break;
				}
				case (5 << 3) | 2: {
					Reader gauge = metric.sub();
					while (gauge.more()) {
						if (gauge.varint() != ((1 << 3) | 2))
							return false;
						Reader data = gauge.sub();
						pointCount++;
						while (data.more()) {
							uint64_t dataTag = data.varint();
							switch (dataTag) {
							case (2 << 3) | 1:
								point.startUnixNano = data.fixed64();
								break;
							case (3 << 3) | 1:
								point.endUnixNano = data.fixed64();
								break;
							case (4 << 3) | 1: {
								uint64_t bits = data.fixed64();
								std::memcpy(&point.doubleValue, &bits, sizeof bits);
								point.isInteger = false;
								break;
							}
							case (6 << 3) | 1:
								point.integerValue = (int64_t)data.fixed64();
								point.isInteger = true;
								break;
							default:
								return false;
							}
						}
						if (!data.ok)
							return false;
					}
					if (!gauge.ok)
						return false;
					break;
				}
				default:
					return false;
				}
			}
			if (!metric.ok || pointCount != 1 || name.empty() || p_points.contains(name))
				return false;
			p_points[name] = point;
			break;
		}
		default:
			return false;
		}
	}
	return record.ok;
}

struct Expected {
	char const* name;
	char const* unit;
	bool isInteger;
	double value;
};

// Fixed inputs: every step 2 ms but tick 100 at 10 ms; every commit wait 4 ms but tick 200 at 16 ms.
netphys::ServerGaugeSummary aMinuteOfKnownTicks() {
	netphys::ServerGaugeWindow window;
	window.begin(START_US, START_UNIX_NANO);
	for (uint64_t tick = 0; tick < TICKS; tick++) {
		window.recordStep(tick == 100 ? 10000 : 2000);
		window.recordCommitWait(tick == 200 ? 16000 : 4000);
		if (window.due(START_US + tick * 15625, MINUTE_US))
			return netphys::ServerGaugeSummary{}; // closed early: every expected value below then misses
	}
	if (!window.due(START_US + MINUTE_US, MINUTE_US))
		return netphys::ServerGaugeSummary{};
	return window.close(START_US + MINUTE_US, START_UNIX_NANO + MINUTE_US * 1000, 9, 3);
}

int checkSummary(netphys::ServerGaugeSummary const& p_summary, std::string* p_recordOut) {
	const Expected expected[] = {
		{ "netphysd.tick_rate", "1/s", false, 64.0 },
		{ "netphysd.step_ms.mean", "ms", false, 7688000.0 / 3840.0 / 1000.0 },
		{ "netphysd.step_ms.max", "ms", false, 10.0 },
		{ "netphysd.commit_wait_ms.mean", "ms", false, 4.003125 },
		{ "netphysd.commit_wait_ms.max", "ms", false, 16.0 },
		{ "netphysd.awake_cubes", "{cube}", true, 9 },
		{ "netphysd.sessions", "{session}", true, 3 },
	};
	std::string record = netphys::encodeServerGaugeRecord(p_summary);
	if (p_recordOut)
		*p_recordOut = record;
	std::string scope;
	std::map<std::string, DecodedPoint> points;
	if (!decodeRecord(record, scope, points)) {
		std::printf("FAIL record is not a valid ScopeMetrics message\n");
		return 1;
	}
	int failures = 0;
	if (p_recordOut) {
		// Pinned after decoding this record with protoc against opentelemetry-proto v1.5.0, so the encoder and
		// this decoder cannot drift together.
		uint64_t hash = 0xcbf29ce484222325ull;
		for (char byte : record)
			hash = (hash ^ (uint8_t)byte) * 0x100000001b3ull;
		bool pinned = record.size() == 448 && hash == 0x052e2b0af364c8deull;
		std::printf(
		    "%s record is the pinned 448 bytes (fnv1a %016llx)\n", pinned ? "ok  " : "FAIL", (unsigned long long)hash);
		failures += pinned ? 0 : 1;
	}
	if (scope != "netphysd" || points.size() != std::size(expected)) {
		std::printf("FAIL scope '%s' with %zu metrics\n", scope.c_str(), points.size());
		failures++;
	}
	for (Expected const& want : expected) {
		auto found = points.find(want.name);
		if (found == points.end()) {
			std::printf("FAIL %s missing\n", want.name);
			failures++;
			continue;
		}
		DecodedPoint const& got = found->second;
		double value = got.isInteger ? (double)got.integerValue : got.doubleValue;
		bool same = got.isInteger == want.isInteger && got.unit == want.unit && std::isfinite(value) &&
		            std::fabs(value - want.value) <= 1e-9 && got.startUnixNano == START_UNIX_NANO &&
		            got.endUnixNano == START_UNIX_NANO + MINUTE_US * 1000;
		std::printf("%s %s = %.9f %s\n", same ? "ok  " : "FAIL", want.name, value, got.unit.c_str());
		failures += same ? 0 : 1;
	}
	return failures;
}

// A window with no ticks and no elapsed time must give zeros, never NaN or infinity.
int checkEmptyWindow() {
	netphys::ServerGaugeWindow window;
	window.begin(START_US, START_UNIX_NANO);
	netphys::ServerGaugeSummary summary = window.close(START_US, START_UNIX_NANO, 0, 0);
	bool zero = summary.ticksPerSecond == 0.0 && summary.stepMeanMs == 0.0 && summary.stepMaxMs == 0.0 &&
	            summary.commitWaitMeanMs == 0.0 && summary.commitWaitMaxMs == 0.0;
	std::printf("%s empty window gives zeros\n", zero ? "ok  " : "FAIL");
	return zero ? 0 : 1;
}

constexpr char FAKE_KEY[] = "fake-push-key-0123";
constexpr uint64_t GRANTED_NODE = 7;
constexpr uint64_t UNGRANTED_NODE = 8;

// One loopback HTTP listener that answers 200 and keeps what it was sent.
struct StubCollector {
	int listenFd = -1;
	uint16_t port = 0;
	std::atomic<int> connections{ 0 };
	std::string received;
	std::thread server;

	bool open() {
		listenFd = socket(AF_INET, SOCK_STREAM, 0);
		sockaddr_in address{};
		address.sin_family = AF_INET;
		address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		socklen_t length = sizeof address;
		if (bind(listenFd, (sockaddr*)&address, sizeof address) != 0 || listen(listenFd, 4) != 0 ||
		    getsockname(listenFd, (sockaddr*)&address, &length) != 0)
			return false;
		port = ntohs(address.sin_port);
		server = std::thread([this]() {
			pollfd waiting{ listenFd, POLLIN, 0 };
			if (::poll(&waiting, 1, 2000) <= 0)
				return;
			int client = accept(listenFd, nullptr, nullptr);
			connections++;
			char buffer[4096];
			for (;;) {
				size_t headerEnd = received.find("\r\n\r\n");
				if (headerEnd != std::string::npos) {
					size_t at = received.find("Content-Length: ");
					size_t want = at == std::string::npos ? 0 : (size_t)atol(received.c_str() + at + 16);
					if (received.size() >= headerEnd + 4 + want)
						break;
				}
				ssize_t got = recv(client, buffer, sizeof buffer, 0);
				if (got <= 0)
					break;
				received.append(buffer, (size_t)got);
			}
			char const reply[] = "HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
			send(client, reply, sizeof reply - 1, MSG_NOSIGNAL);
			close(client);
		});
		return true;
	}
	void finish() {
		if (server.joinable())
			server.join();
		close(listenFd);
	}
};

uint64_t monotonicUs() {
	return (uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(
	           std::chrono::steady_clock::now().time_since_epoch())
	    .count();
}

std::map<std::string, std::string> sinkStore(uint16_t p_port) {
	std::map<std::string, std::string> store;
	netphys::MetricsSink sink;
	sink.url = "http://127.0.0.1:" + std::to_string(p_port);
	sink.resource = { { "push_key", FAKE_KEY }, { "service.name", "netphysd" } };
	for (auto const& write : netphys::metricsSinkWrites(sink))
		store[write.first] = write.second;
	for (auto const& write : netphys::metricsSinkGrantWrites(GRANTED_NODE))
		store[write.first] = write.second;
	return store;
}

// Returns the failures; r_body is what netphysd would post.
int postThroughStub(uint64_t p_nodeId, std::string const& p_record, bool p_expectPost, std::string* r_body) {
	StubCollector stub;
	if (!stub.open()) {
		std::printf("FAIL cannot open the stub collector\n");
		return 1;
	}
	std::map<std::string, std::string> store = sinkStore(stub.port);
	netphys::MetricsPost post;
	bool started = false;
	{
		MemTxn txn{ &store };
		started = valueOr(netphys::startMetricsPost(txn, p_nodeId, p_record, post, monotonicUs(), 2000000), false);
	}
	while (started && post.poll(monotonicUs()) != netphys::MetricsPost::State::DONE &&
	       post.current() != netphys::MetricsPost::State::FAILED)
		usleep(1000);
	stub.finish();
	int failures = 0;
	if (!p_expectPost) {
		bool silent = !started && stub.connections == 0;
		std::printf("%s node %llu without the grant opened %d connections\n",
		            silent ? "ok  " : "FAIL",
		            (unsigned long long)p_nodeId,
		            stub.connections.load());
		return silent ? 0 : 1;
	}
	netphys::MetricsSink sink;
	{
		MemTxn txn{ &store };
		sink = valueOr(netphys::loadMetricsSink(txn, p_nodeId), std::optional<netphys::MetricsSink>{})
		           .value_or(netphys::MetricsSink{});
	}
	std::string body = netphys::encodeMetricsExportRequest(sink, p_record);
	if (r_body)
		*r_body = body;
	size_t headerEnd = stub.received.find("\r\n\r\n");
	std::string head = stub.received.substr(0, headerEnd);
	std::string got = headerEnd == std::string::npos ? "" : stub.received.substr(headerEnd + 4);
	bool delivered = post.current() == netphys::MetricsPost::State::DONE && post.status() == 200;
	bool identical = got == body && body.find(FAKE_KEY) != std::string::npos;
	bool headClean = head.rfind("POST /v1/metrics HTTP/1.1\r\n", 0) == 0 && head.find(FAKE_KEY) == std::string::npos;
	std::printf("%s post through REBAC delivered with status %d\n", delivered ? "ok  " : "FAIL", post.status());
	std::printf("%s stub received the %zu-byte body byte for byte\n", identical ? "ok  " : "FAIL", body.size());
	std::printf("%s the key is in the body only, not the request line or headers\n", headClean ? "ok  " : "FAIL");
	failures += (delivered ? 0 : 1) + (identical ? 0 : 1) + (headClean ? 0 : 1);
	return failures;
}

} // namespace

int main(int argc, char** argv) {
	std::string mode = argc > 1 ? argv[1] : "";
	if (mode == "check") {
		std::string record;
		int failures = checkSummary(aMinuteOfKnownTicks(), &record) + checkEmptyWindow();
		std::string body;
		failures += postThroughStub(GRANTED_NODE, record, true, &body);
		if (argc > 2) {
			FILE* file = std::fopen(argv[2], "wb");
			if (!file || std::fwrite(body.data(), 1, body.size(), file) != body.size()) {
				std::printf("FAIL cannot write %s\n", argv[2]);
				failures++;
			}
			if (file)
				std::fclose(file);
		}
		std::printf("RESULT: %s server gauges, %d failures\n", failures == 0 ? "PASS" : "FAIL", failures);
		return failures == 0 ? 0 : 1;
	}
	if (mode == "control") {
		netphys::ServerGaugeSummary planted = aMinuteOfKnownTicks();
		planted.stepMaxMs = planted.stepMeanMs; // the planted aggregation: max dropped, mean reported in its place
		bool caught = checkSummary(planted, nullptr) == 1;
		std::printf("RESULT: %s control, planted dropped step max %s\n",
		            caught ? "PASS" : "FAIL",
		            caught ? "caught" : "not caught");
		std::string record = netphys::encodeServerGaugeRecord(aMinuteOfKnownTicks());
		bool silent = postThroughStub(UNGRANTED_NODE, record, false, nullptr) == 0;
		std::printf("RESULT: %s control, node without the may_read grant %s\n",
		            silent ? "PASS" : "FAIL",
		            silent ? "sent nothing" : "posted");
		return caught && silent ? 0 : 1;
	}
	std::fprintf(stderr, "usage: server_gauges_proof check [body-file] | control\n");
	return 2;
}
