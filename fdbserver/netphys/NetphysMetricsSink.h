// fdbserver/netphys/NetphysMetricsSink.h — where netphysd posts its gauges, read from the store through REBAC.
//
// The sink is store data like any other: the collector URL and the resource attributes (the push key is one
// of them) are rows, and a node reads them only when RelEngine proves may_read(node:<id>, metrics_sink).
// Secrets live in values, never in keys. netphysd, seed and the proof share these builders.
#pragma once

#include "fdbserver/netphys/RelEngine.h"

#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace netphys {

inline constexpr char METRICS_SINK_OBJECT[] = "metrics_sink";
inline constexpr char METRICS_SINK_PERMISSION[] = "may_read";

struct MetricsSink {
	std::string url;
	std::vector<std::pair<std::string, std::string>> resource; // OTLP resource attributes, in key order
};

inline std::string metricsSinkSubject(uint64_t p_nodeId) {
	return "node:" + std::to_string(p_nodeId);
}
inline ByteString metricsSinkUrlKey() {
	return releng::encodeTuple({ ByteView("metrics_sink"), ByteView("url") });
}
inline ByteString metricsSinkResourcePrefix() {
	return releng::encodeTuple({ ByteView("metrics_sink"), ByteView("resource") });
}
inline ByteString metricsSinkResourceKey(std::string const& p_attribute) {
	return releng::encodeTuple({ ByteView("metrics_sink"), ByteView("resource"), ByteView(p_attribute) });
}

// The grant as a binary EDB fact plus its reverse index, the shape RelEngine resolves.
inline std::vector<std::pair<ByteString, ByteString>> metricsSinkGrantWrites(uint64_t p_nodeId) {
	std::string subject = metricsSinkSubject(p_nodeId);
	return {
		{ releng::encodeTuple(
		      { ByteView("edb"), ByteView(METRICS_SINK_PERMISSION), subject, ByteView(METRICS_SINK_OBJECT) }),
		  "" },
		{ releng::encodeTuple(
		      { ByteView("edbr"), ByteView(METRICS_SINK_PERMISSION), ByteView(METRICS_SINK_OBJECT), subject }),
		  "" },
	};
}

inline std::vector<std::pair<ByteString, ByteString>> metricsSinkWrites(MetricsSink const& p_sink) {
	std::vector<std::pair<ByteString, ByteString>> writes{ { metricsSinkUrlKey(), p_sink.url } };
	for (std::pair<std::string, std::string> const& attribute : p_sink.resource) {
		writes.emplace_back(metricsSinkResourceKey(attribute.first), attribute.second);
	}
	return writes;
}

// No node id, no grant or no URL row: nullopt, and the node sends nothing.
template <class Txn>
typename Txn::template Result<std::optional<MetricsSink>> loadMetricsSink(Txn& p_txn, uint64_t p_nodeId) {
	if (p_nodeId == 0) {
		co_return std::nullopt;
	}
	std::vector<std::vector<ByteString>> proofs;
	co_await RelEngine<Txn>::query(p_txn,
	                               ByteView(METRICS_SINK_PERMISSION),
	                               { ByteString(metricsSinkSubject(p_nodeId)), ByteString(METRICS_SINK_OBJECT) },
	                               proofs);
	if (proofs.empty()) {
		co_return std::nullopt;
	}
	std::optional<ByteString> url = co_await p_txn.get(metricsSinkUrlKey());
	if (!url.has_value() || url->empty()) {
		co_return std::nullopt;
	}
	MetricsSink sink;
	sink.url = *url;
	ByteString prefix = metricsSinkResourcePrefix();
	RangeResult rows = co_await p_txn.getRange(prefix, releng::strinc(prefix), 100);
	for (KeyValue const& row : rows) {
		sink.resource.emplace_back(releng::decodeTrailingElement(row.key, prefix), row.value);
	}
	co_return sink;
}

namespace metrics_sink_detail {
inline void putVarint(std::string& p_out, uint64_t p_value) {
	while (p_value >= 0x80) {
		p_out.push_back((char)((p_value & 0x7f) | 0x80));
		p_value >>= 7;
	}
	p_out.push_back((char)p_value);
}
inline std::string field(uint32_t p_number, std::string const& p_payload) {
	std::string out;
	putVarint(out, ((uint64_t)p_number << 3) | 2);
	putVarint(out, p_payload.size());
	return out + p_payload;
}
} // namespace metrics_sink_detail

// ExportMetricsServiceRequest{ resource_metrics 1: ResourceMetrics{ resource 1, scope_metrics 2 } }, with
// Resource.attributes 1 as KeyValue{ key 1, value 2: AnyValue{ string_value 1 } }.
inline std::string encodeMetricsExportRequest(MetricsSink const& p_sink, std::string const& p_scopeMetricsRecord) {
	using metrics_sink_detail::field;
	std::string attributes;
	for (std::pair<std::string, std::string> const& attribute : p_sink.resource) {
		attributes += field(1, field(1, attribute.first) + field(2, field(1, attribute.second)));
	}
	return field(1, field(1, attributes) + field(2, p_scopeMetricsRecord));
}

} // namespace netphys
