// TcpDirect: authenticated, sealed sessions over TCP to the addresses it is handed (Architecture
// §12.2, §12.4); a call succeeds only if `to` itself answered. Threads: one accepts, one reads each
// inbound session and runs its chained puts and probes, DISPATCH_THREADS run the other calls, so
// the handler must be thread-safe. call() is thread-safe and calls to one session take turns. It
// outlives its callers; `addresses` is asked under a lock and must not change while calls run.
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "common/address.hpp"
#include "common/bounded_queue.hpp"
#include "common/crypto.hpp"
#include "net/api.hpp"
#include "transport/api.hpp"
#include "transport/tcp_direct/session.hpp"

namespace gfs{

struct TcpEndpoint{
	KeyPair self;
	Credential credential;  // what this peer presents: its key and certificate chain
	std::string host = "127.0.0.1";
	uint16_t port = 0;  // 0: any free port
	// who may send calls once the handshake proved their key; unset admits every key
	// NOLINTNEXTLINE(readability-redundant-member-init): GCC's -Wmissing-field-initializers needs it
	std::function<Result<void>(const Credential &)> admit = {};
	uint64_t memory_bytes = MEM_LIMIT;               // inbound requests and answers held at once
	bool relays = false;                             // forwards sessions for peers behind it (RELAY)
	std::optional<PeerId> relay_via = std::nullopt;  // the relay this peer is reached through
	std::chrono::milliseconds upgrade_every = UPGRADE_INTERVAL;  // relayed sessions try direct
	size_t sessions_per_peer = SESSIONS_PER_PEER;                // outbound, at most
	size_t piece_threads = PIECE_THREADS;                        // seal and open a frame's records
};

class TcpDirect final : public ITransport{
	struct Private{
		explicit Private() = default;
	};

public:
	using Deadline = net::Deadline;
	// where a peer might be reached, best path kind first: discovery answers it
	using Addresses = std::function<std::vector<PeerAddress>(const PeerId &)>;

	// listens on the endpoint's address; `addresses` tells where other peers are
	[[nodiscard]] static Result<std::unique_ptr<TcpDirect>> open(TcpEndpoint endpoint, Addresses addresses);
	TcpDirect(Private passkey, TcpEndpoint endpoint, Addresses addresses, net::Socket listener);
	TcpDirect(const TcpDirect &) = delete;
	TcpDirect &operator=(const TcpDirect &) = delete;
	~TcpDirect() override;

	[[nodiscard]] Result<Bytes> call(const Call &call) override;
	[[nodiscard]] std::optional<PeerId> relay_of(const PeerId &peer) override;
	void serve(Handler handler) override;

	// the port actually listened on
	[[nodiscard]] uint16_t port() const { return port_; }
	// inbound handshakes, keys, frames and sessions refused so far
	[[nodiscard]] uint64_t refused() const { return refused_; }

private:
	struct Session;
	struct Job;
	using SessionResult = Result<std::shared_ptr<Session>>;

	void accept_loop();
	void adopt(net::Socket sock);
	void read_loop(net::Socket sock);
	void serve_session(net::Socket sock, const Result<Bytes> &hello);
	[[nodiscard]] bool relay(net::Socket sock, const RelayRequest &request);
	[[nodiscard]] bool park(net::Socket sock, const RelayRequest &request);
	void standby_loop();
	[[nodiscard]] bool woken(net::Socket sock, Deadline until) const;
	[[nodiscard]] Result<net::Socket> dial(const PeerId &relay, const RelayRequest &request,
	                                       Deadline deadline);
	void serve_calls(net::Socket sock, Link &from);
	[[nodiscard]] bool serve_one(net::Socket sock, Link &from, uint32_t size,
	                             const std::shared_ptr<const void> &budget);
	[[nodiscard]] bool reserve(uint64_t bytes);
	void release(uint64_t bytes) { held_bytes_ -= bytes; }
	[[nodiscard]] Response answer(const Credential &from, Request request,
	                              std::shared_ptr<const void> budget);
	[[nodiscard]] Result<Bytes> run(const Credential &from, const Request &request);
	void dispatch_loop();
	[[nodiscard]] SessionResult session_to(const PeerId &peer, Deadline deadline);
	[[nodiscard]] SessionResult attempt(const PeerId &peer, const PeerAddress &path, Deadline deadline);
	[[nodiscard]] SessionResult connect(const PeerId &peer, Deadline deadline, bool direct_only);
	void drop(const PeerId &peer, const std::shared_ptr<Session> &session);

	TcpEndpoint endpoint_;
	Addresses addresses_;
	net::Socket listener_;
	uint16_t port_;
	std::atomic<bool> stopping_{false};
	std::atomic<uint64_t> refused_{0};
	std::atomic<uint64_t> held_bytes_{0};  // of endpoint_.memory_bytes
	std::atomic<size_t> racing_{0};        // connect attempts still running, waited for on exit
	BoundedQueue<std::shared_ptr<Job>> jobs_;

	// mutexes, not queues, below: each guards a small table several threads update in place, and no
	// work is handed over
	std::mutex handler_mutex_;
	Handler handler_;

	std::mutex sessions_mutex_;  // outbound sessions, and asks of addresses_
	std::multimap<PeerId, std::shared_ptr<Session>> sessions_;
	std::set<PeerId> connecting_;        // the peers a caller is connecting to
	std::condition_variable connected_;  // a connect ended

	std::mutex inbound_mutex_;  // sockets of inbound sessions, shut down on destruction
	std::condition_variable readers_done_;
	std::set<net::Socket> inbound_;
	// inbound sockets still in their handshake, by deadline
	std::map<net::Socket, Deadline> handshaking_;
	// a relay's parked sockets, by peer, oldest first
	std::map<PeerId, std::deque<net::Socket>> standby_;
	std::map<PeerId, uint64_t> standby_until_;  // the latest standby each peer parked, while it lasts

	std::thread acceptor_;  // last: they start once everything above exists
	std::vector<std::thread> dispatchers_;
	std::thread standby_thread_;  // keeps a connection parked at relay_via, if set
};

}  // namespace gfs
