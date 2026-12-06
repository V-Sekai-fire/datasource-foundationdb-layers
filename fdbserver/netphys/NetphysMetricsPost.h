// fdbserver/netphys/NetphysMetricsPost.h — one nonblocking HTTP POST of an OTLP body, polled from the loop.
//
// TLS is picotls on the mbedTLS that fz already links, so netphysd gains no shared library. mbedTLS here is
// built without threads and QUIC shares its state, so every TLS call stays on the loop thread; only the
// name lookup runs on a helper thread.
#pragma once

#include "fdbserver/netphys/NetphysMetricsSink.h"

#include <picotls.h>
#include <ptls_mbedtls.h>

#include <mbedtls/x509_crt.h>

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <fstream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <thread>

#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

// Declared in ptls_mbedtls_sign.c but not in its header: a verifier over trust roots already parsed.
extern "C" ptls_mbedtls_verify_certificate_t* ptls_mbedssl_init_verify_certificate_complete(
    mbedtls_x509_crt* p_trust_ca,
    mbedtls_x509_crl* p_trust_crl,
    int (*p_f_vrfy)(void*, mbedtls_x509_crt*, int, uint32_t*),
    void* p_vrfy);

namespace netphys {

struct CollectorUrl {
	bool secure = true;
	std::string host;
	std::string port;
	std::string path;
};

// https://host[:port][/base] -> POST <base>/v1/metrics. Plain http is accepted only for loopback, so a bad
// sink row cannot send the push key in the clear.
inline std::optional<CollectorUrl> parseCollectorUrl(std::string const& p_url) {
	CollectorUrl url;
	std::string rest;
	if (p_url.rfind("https://", 0) == 0) {
		rest = p_url.substr(8);
	} else if (p_url.rfind("http://", 0) == 0) {
		url.secure = false;
		rest = p_url.substr(7);
	} else {
		return std::nullopt;
	}
	size_t slash = rest.find('/');
	std::string authority = rest.substr(0, slash);
	std::string base = slash == std::string::npos ? "" : rest.substr(slash);
	while (!base.empty() && base.back() == '/') {
		base.pop_back();
	}
	url.path = base + "/v1/metrics";
	size_t colon = authority.rfind(':');
	url.host = authority.substr(0, colon);
	url.port = colon == std::string::npos ? (url.secure ? "443" : "80") : authority.substr(colon + 1);
	if (url.host.empty() || url.port.empty()) {
		return std::nullopt;
	}
	if (!url.secure && url.host != "127.0.0.1" && url.host != "localhost") {
		return std::nullopt;
	}
	return url;
}

inline std::string metricsHttpRequest(CollectorUrl const& p_url, std::string const& p_body) {
	return "POST " + p_url.path + " HTTP/1.1\r\nHost: " + p_url.host +
	       "\r\nContent-Type: application/x-protobuf\r\nContent-Length: " + std::to_string(p_body.size()) +
	       "\r\nConnection: close\r\n\r\n" + p_body;
}

class MetricsPost {
public:
	enum class State { IDLE, RESOLVING, CONNECTING, HANDSHAKING, SENDING, RECEIVING, DONE, FAILED };

	MetricsPost() = default;
	MetricsPost(MetricsPost const&) = delete;
	MetricsPost& operator=(MetricsPost const&) = delete;
	~MetricsPost() { reset(); }

	// The trust roots for https, parsed once. False when the bundle has no usable root.
	bool loadRoots(std::string const& p_bundlePath) {
		if (verifier != nullptr) {
			return true;
		}
		std::ifstream file(p_bundlePath, std::ios::binary);
		std::stringstream pem;
		pem << file.rdbuf();
		std::string text = pem.str();
		if (text.empty() || ptls_mbedtls_init() != 0) {
			return false;
		}
		mbedtls_x509_crt* roots = new mbedtls_x509_crt;
		mbedtls_x509_crt_init(roots);
		// A positive return counts roots that did not parse; the others are kept.
		if (mbedtls_x509_crt_parse(roots, (unsigned char const*)text.c_str(), text.size() + 1) < 0) {
			mbedtls_x509_crt_free(roots);
			delete roots;
			return false;
		}
		verifier = ptls_mbedssl_init_verify_certificate_complete(roots, nullptr, nullptr, nullptr);
		return verifier != nullptr;
	}

	// Starts one POST; a post still in flight is dropped, never queued.
	void start(CollectorUrl const& p_url, std::string const& p_body, uint64_t p_nowUs, uint64_t p_timeoutUs) {
		reset();
		url = p_url;
		request = metricsHttpRequest(p_url, p_body);
		deadlineUs = p_nowUs + p_timeoutUs;
		if (url.secure && verifier == nullptr) {
			state = State::FAILED;
			return;
		}
		std::shared_ptr<Resolution> pending = std::make_shared<Resolution>();
		resolution = pending;
		std::string host = url.host, port = url.port;
		std::thread([pending, host, port]() {
			addrinfo hints{};
			hints.ai_family = AF_UNSPEC;
			hints.ai_socktype = SOCK_STREAM;
			if (getaddrinfo(host.c_str(), port.c_str(), &hints, &pending->result) != 0) {
				pending->result = nullptr;
			}
			pending->done.store(true, std::memory_order_release);
		}).detach();
		state = State::RESOLVING;
	}

	State poll(uint64_t p_nowUs) {
		switch (state) {
		case State::IDLE:
		case State::DONE:
		case State::FAILED:
			return state;
		default:
			break;
		}
		if (p_nowUs >= deadlineUs || !advance()) {
			failedState = state;
			closeSocket();
			state = State::FAILED;
		}
		return state;
	}

	State current() const { return state; }
	void clear() { reset(); }
	int status() const { return httpStatus; }
	int tlsFailure() const { return tlsError; }
	State failedIn() const { return failedState; }

private:
	struct Resolution {
		std::atomic<bool> done{ false };
		addrinfo* result = nullptr;
		~Resolution() {
			if (result != nullptr) {
				freeaddrinfo(result);
			}
		}
	};

	bool advance() {
		switch (state) {
		case State::RESOLVING:
			return resolve();
		case State::CONNECTING:
			return connected();
		case State::HANDSHAKING:
			return flush() && handshake();
		case State::SENDING:
			if (!flush()) {
				return false;
			}
			if (outgoing.empty()) {
				state = State::RECEIVING;
			}
			return true;
		case State::RECEIVING:
			return receive();
		default:
			return true;
		}
	}

	bool resolve() {
		if (!resolution->done.load(std::memory_order_acquire)) {
			return true;
		}
		addrinfo* address = resolution->result;
		if (address == nullptr) {
			return false;
		}
		socketFd = socket(address->ai_family, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
		if (socketFd < 0) {
			return false;
		}
		if (connect(socketFd, address->ai_addr, address->ai_addrlen) != 0 && errno != EINPROGRESS) {
			return false;
		}
		state = State::CONNECTING;
		return true;
	}

	bool connected() {
		pollfd check{ socketFd, POLLOUT, 0 };
		if (::poll(&check, 1, 0) <= 0) {
			return true;
		}
		int error = 0;
		socklen_t length = sizeof error;
		if (getsockopt(socketFd, SOL_SOCKET, SO_ERROR, &error, &length) != 0 || error != 0) {
			return false;
		}
		if (!url.secure) {
			outgoing = request;
			state = State::SENDING;
			return flush();
		}
		static ptls_key_exchange_algorithm_t* keyExchanges[] = { &ptls_mbedtls_x25519,
			                                                     &ptls_mbedtls_secp256r1,
			                                                     nullptr };
		static ptls_cipher_suite_t* cipherSuites[] = {
			&ptls_mbedtls_aes128gcmsha256, &ptls_mbedtls_aes256gcmsha384, &ptls_mbedtls_chacha20poly1305sha256, nullptr
		};
		context = ptls_context_t{};
		context.random_bytes = ptls_mbedtls_random_bytes;
		context.get_time = &ptls_get_time;
		context.key_exchanges = keyExchanges;
		context.cipher_suites = cipherSuites;
		context.verify_certificate = &verifier->super;
		tls = ptls_client_new(&context);
		if (tls == nullptr || ptls_set_server_name(tls, url.host.c_str(), 0) != 0) {
			return false;
		}
		state = State::HANDSHAKING;
		return feedHandshake(nullptr, 0);
	}

	bool feedHandshake(uint8_t const* p_input, size_t p_length) {
		ptls_buffer_t sendBuffer;
		ptls_buffer_init(&sendBuffer, (void*)"", 0);
		size_t offset = 0;
		int result = PTLS_ERROR_IN_PROGRESS;
		do {
			size_t consumed = p_length - offset;
			result =
			    ptls_handshake(tls, &sendBuffer, p_input == nullptr ? nullptr : p_input + offset, &consumed, nullptr);
			offset += consumed;
		} while (result == PTLS_ERROR_IN_PROGRESS && offset < p_length);
		outgoing.append((char const*)sendBuffer.base, sendBuffer.off);
		ptls_buffer_dispose(&sendBuffer);
		switch (result) {
		case PTLS_ERROR_IN_PROGRESS:
			return flush();
		case 0: {
			ptls_buffer_t record;
			ptls_buffer_init(&record, (void*)"", 0);
			bool sealed = ptls_send(tls, &record, request.data(), request.size()) == 0;
			outgoing.append((char const*)record.base, record.off);
			ptls_buffer_dispose(&record);
			early.assign((char const*)p_input + offset, p_length - offset);
			state = State::SENDING;
			return sealed && flush();
		}
		default:
			tlsError = result;
			return false;
		}
	}

	bool handshake() {
		uint8_t buffer[16384];
		ssize_t got = recv(socketFd, buffer, sizeof buffer, 0);
		if (got < 0) {
			return errno == EAGAIN || errno == EWOULDBLOCK;
		}
		if (got == 0) {
			return false;
		}
		return feedHandshake(buffer, (size_t)got);
	}

	bool flush() {
		while (!outgoing.empty()) {
			ssize_t sent = send(socketFd, outgoing.data(), outgoing.size(), MSG_NOSIGNAL);
			if (sent < 0) {
				return errno == EAGAIN || errno == EWOULDBLOCK;
			}
			outgoing.erase(0, (size_t)sent);
		}
		return true;
	}

	bool appendResponse(uint8_t const* p_input, size_t p_length) {
		if (!url.secure) {
			response.append((char const*)p_input, p_length);
			return true;
		}
		ptls_buffer_t plain;
		ptls_buffer_init(&plain, (void*)"", 0);
		size_t offset = 0;
		bool ok = true;
		while (ok && offset < p_length) {
			size_t consumed = p_length - offset;
			int result = ptls_receive(tls, &plain, p_input + offset, &consumed);
			offset += consumed;
			switch (result) {
			case 0:
				break;
			case PTLS_ERROR_CLASS_PEER_ALERT + PTLS_ALERT_CLOSE_NOTIFY:
				offset = p_length; // the reply came before the close, so it is already in plain
				break;
			default:
				tlsError = result;
				ok = false;
				break;
			}
		}
		response.append((char const*)plain.base, plain.off);
		ptls_buffer_dispose(&plain);
		return ok;
	}

	bool receive() {
		if (!early.empty()) {
			std::string input;
			input.swap(early);
			if (!appendResponse((uint8_t const*)input.data(), input.size())) {
				return false;
			}
		}
		uint8_t buffer[16384];
		ssize_t got = recv(socketFd, buffer, sizeof buffer, 0);
		if (got < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
			return false;
		}
		if (got > 0 && !appendResponse(buffer, (size_t)got)) {
			return false;
		}
		size_t lineEnd = response.find("\r\n");
		if (lineEnd != std::string::npos) {
			// "HTTP/1.1 200 OK": the status is the second word.
			size_t space = response.find(' ');
			httpStatus = space < lineEnd ? atoi(response.c_str() + space + 1) : 0;
			closeSocket();
			state = httpStatus >= 200 && httpStatus < 300 ? State::DONE : State::FAILED;
			return true;
		}
		return got != 0;
	}

	void closeSocket() {
		if (tls != nullptr) {
			ptls_free(tls);
			tls = nullptr;
		}
		if (socketFd >= 0) {
			close(socketFd);
			socketFd = -1;
		}
	}

	void reset() {
		closeSocket();
		resolution.reset();
		request.clear();
		outgoing.clear();
		early.clear();
		response.clear();
		httpStatus = 0;
		tlsError = 0;
		failedState = State::IDLE;
		state = State::IDLE;
	}

	State state = State::IDLE;
	CollectorUrl url;
	std::string request;
	std::string outgoing;
	std::string early; // bytes that came after the handshake's last message
	std::string response;
	int httpStatus = 0;
	int tlsError = 0; // the picotls or alert code a handshake failed with, for the log
	State failedState = State::IDLE;
	uint64_t deadlineUs = 0;
	int socketFd = -1;
	std::shared_ptr<Resolution> resolution;
	ptls_mbedtls_verify_certificate_t* verifier = nullptr;
	ptls_context_t context{};
	ptls_t* tls = nullptr;
};

// Loads the sink through REBAC and starts the post. False, with nothing sent, when the node may not read the
// sink or its URL is not one parseCollectorUrl accepts.
template <class Txn>
typename Txn::template Result<bool> startMetricsPost(Txn& p_txn,
                                                     uint64_t p_nodeId,
                                                     std::string const& p_scopeMetricsRecord,
                                                     MetricsPost& r_post,
                                                     uint64_t p_nowUs,
                                                     uint64_t p_timeoutUs) {
	std::optional<MetricsSink> sink = co_await loadMetricsSink(p_txn, p_nodeId);
	if (!sink.has_value()) {
		co_return false;
	}
	std::optional<CollectorUrl> url = parseCollectorUrl(sink->url);
	if (!url.has_value()) {
		co_return false;
	}
	r_post.start(*url, encodeMetricsExportRequest(*sink, p_scopeMetricsRecord), p_nowUs, p_timeoutUs);
	co_return true;
}

} // namespace netphys
