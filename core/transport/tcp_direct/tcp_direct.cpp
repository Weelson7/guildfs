#include "transport/tcp_direct/tcp_direct.hpp"

#include <algorithm>
#include <array>
#include <iterator>
#include <string_view>
#include <utility>

#include "common/clock.hpp"
#include "wire/bytes.hpp"

namespace gfs{

namespace{

using Clock = std::chrono::steady_clock;
using net::Socket;
constexpr std::string_view SESSION_DOMAIN = "guildfs session";
constexpr std::string_view RELAY_DOMAIN = "guildfs standby";
constexpr size_t LENGTH_BYTES = sizeof(uint32_t);

// how long the bytes of one frame may still take: given up when they stop moving, not when slow,
// since bytes that moved leave the next ones RPC_TIMEOUT. Never past `ceiling`, the deadline plus
// the frame at SLOW_TRANSFER_BYTES_PER_S, so a peer that trickles bytes is cut.
struct Pace{
	TcpDirect::Deadline until;
	TcpDirect::Deadline ceiling;
};

Pace paced(TcpDirect::Deadline deadline, uint64_t bytes){
	return {.until = deadline, .ceiling = deadline + std::chrono::seconds(bytes / SLOW_TRANSFER_BYTES_PER_S)};
}

void moved(Pace &pace, size_t bytes){
	if (bytes > 0){
		pace.until = std::min(pace.ceiling, std::max(pace.until, Clock::now() + RPC_TIMEOUT));
	}
}

// a send or receive that finds nothing to do after a spurious wake-up waits again
Result<void> send_all(Socket sock, ByteView bytes, Pace &pace){
	for (size_t done = 0; done < bytes.size();){
		const Result<size_t> n = net::wait(sock, net::Ready::write, pace.until)
		                             ? net::send(sock, bytes.subspan(done))
		                             : Result<size_t>(Error{"send timed out"});
		GFS_TRY(n);
		done += n.value();
		moved(pace, n.value());
	}
	return {};
}

Result<void> recv_exact(Socket sock, std::span<std::byte> out, Pace &pace){
	for (size_t done = 0; done < out.size();){
		const Result<size_t> n = net::wait(sock, net::Ready::read, pace.until)
		                             ? net::receive(sock, out.subspan(done))
		                             : Result<size_t>(Error{"receive timed out"});
		GFS_TRY(n);
		done += n.value();
		moved(pace, n.value());
	}
	return {};
}

Result<void> send_frame(Socket sock, ByteView body, TcpDirect::Deadline deadline){
	Bytes header;
	Writer(header).u32(static_cast<uint32_t>(body.size()));
	Pace pace = paced(deadline, body.size());
	const Result<void> sent = send_all(sock, header, pace);
	return sent.ok() ? send_all(sock, body, pace) : sent;
}

// a frame's length, refused above `max_bytes`
Result<uint32_t> recv_length(Socket sock, TcpDirect::Deadline deadline, uint64_t max_bytes){
	Bytes header(LENGTH_BYTES);
	Pace pace = paced(deadline, 0);
	const Result<void> got = recv_exact(sock, header, pace);
	const uint32_t size = got.ok() ? Reader(header).u32() : 0;
	if (size > max_bytes){
		return Error{"a frame of " + std::to_string(size) + " bytes exceeds the limit"};
	}
	return got.ok() ? Result<uint32_t>(size) : Result<uint32_t>(got.error());
}

// the body grows by RECV_CHUNK_BYTES as bytes arrive, so a peer that claims a large frame and sends
// nothing holds one chunk; capacity never exceeds the frame's size
Result<Bytes> recv_body(Socket sock, uint32_t size, TcpDirect::Deadline deadline){
	Bytes body;
	Result<void> got;
	Pace pace = paced(deadline, size);  // one for the whole frame, its chunks share it
	while (got.ok() && body.size() < size){
		const size_t start = body.size();
		const size_t end = start + std::min<uint64_t>(RECV_CHUNK_BYTES, size - start);
		body.reserve(std::min<size_t>(size, std::max(end, 2 * body.capacity())));
		body.resize(end);
		got = recv_exact(sock, std::span(body).subspan(start), pace);
	}
	return got.ok() ? Result<Bytes>(std::move(body)) : Result<Bytes>(got.error());
}

Result<Bytes> recv_frame(Socket sock, TcpDirect::Deadline deadline, uint64_t max_bytes){
	const Result<uint32_t> size = recv_length(sock, deadline, max_bytes);
	return size.ok() ? recv_body(sock, size.value(), deadline) : Result<Bytes>(size.error());
}

// `received`, the peer's first frame, once `body` is sent after it
Result<Bytes> answered(Socket sock, ByteView body, const Result<Bytes> &received,
                       TcpDirect::Deadline deadline){
	const Result<void> sent = received.ok() ? send_frame(sock, body, deadline) : Result<void>{};
	return sent.ok() ? received : Result<Bytes>(sent.error());
}

// copies bytes both ways between `a` and `b` until either closes, fails or idles out, or `stopping`
void splice(Socket a, Socket b, const std::atomic<bool> &stopping){
	Bytes buffer(RECV_CHUNK_BYTES);
	const std::array<Socket, 2> ends{a, b};
	for (auto idle = Clock::now() + SESSION_IDLE_TIMEOUT; !stopping && Clock::now() < idle;){
		const std::array<bool, 2> ready = net::wait_read(ends, Clock::now() + ACCEPT_POLL);
		if (!ready[0] && !ready[1]){
			continue;
		}
		for (size_t i = 0; i < ends.size(); ++i){
			const Result<size_t> n =
				ready.at(i) ? net::receive(ends.at(i), buffer) : Result<size_t>(size_t{0});
			Pace pace = paced(Clock::now() + RPC_TIMEOUT, n.ok() ? n.value() : 0);
			const bool alive =
				n.ok() &&
				(n.value() == 0 || send_all(ends.at(1 - i), ByteView(buffer).first(n.value()), pace).ok());
			if (!alive){
				return;
			}
		}
		idle = Clock::now() + SESSION_IDLE_TIMEOUT;
	}
}

Response response_of(Result<Bytes> result){
	return result.ok() ? Response{.ok = true, .payload = std::move(result).value(), .error = {}}
	                   : Response{.ok = false, .payload = {}, .error = result.error().message};
}

// sends `body` and returns the next frame, of at most `max_bytes`; a send slower than
// transfer_timeout counted pushes the wait for the answer back by as much
Result<Bytes> exchange(Socket sock, ByteView body, TcpDirect::Deadline deadline, uint64_t max_bytes){
	const TcpDirect::Deadline counted = Clock::now() + transfer_timeout(body.size()) - RPC_TIMEOUT;
	const Result<void> sent = send_frame(sock, body, deadline);
	const auto late = std::max(Clock::duration::zero(), Clock::now() - counted);
	return sent.ok() ? recv_frame(sock, deadline + late, max_bytes) : Result<Bytes>(sent.error());
}

// the other side's proven key and chain, and the session keys. The initiator passes a null `first`
// and speaks first; the responder answers the hello it already read. A hello with this peer's own
// key or nonce is a reflection and is refused.
Result<Link> handshake(Socket sock, const TcpEndpoint &self, TcpDirect::Deadline deadline,
                       const Result<Bytes> *first){
	const Side side = first == nullptr ? Side::initiator : Side::responder;
	const KxPair ours = kx_pair();
	Hello mine{.key = self.self.public_key, .nonce = {}, .exchange = ours.public_key};
	random_bytes(mine.nonce);
	const Result<Bytes> hello_frame =
		first == nullptr ? exchange(sock, encode_hello(mine), deadline, MAX_HANDSHAKE_FRAME_BYTES)
						 : answered(sock, encode_hello(mine), *first, deadline);
	Result<Hello> theirs =
		hello_frame.ok() ? decode_hello(hello_frame.value()) : Result<Hello>(hello_frame.error());
	if (theirs.ok() && (theirs.value().key == mine.key || theirs.value().nonce == mine.nonce)){
		theirs = Error{"the peer reflected this peer's own hello"};
	}
	GFS_TRY(theirs);
	const Side their_side = side == Side::initiator ? Side::responder : Side::initiator;
	const Auth auth{.signature = sign(self.self, SESSION_DOMAIN, transcript(side, mine, theirs.value())),
	                .proof = self.credential.proof};
	const Result<Bytes> auth_frame = exchange(sock, encode_auth(auth), deadline, MAX_HANDSHAKE_FRAME_BYTES);
	const Result<Auth> proof =
		auth_frame.ok() ? decode_auth(auth_frame.value()) : Result<Auth>(auth_frame.error());
	GFS_TRY(proof);
	const std::optional<SessionKeys> keys =
		session_keys(ours, theirs.value().exchange, side == Side::initiator);
	if (!keys || !signature_valid(theirs.value().key, SESSION_DOMAIN,
	                              transcript(their_side, theirs.value(), mine), proof.value().signature)){
		return Error{"peer " + short_hex(theirs.value().key) + " did not prove its key"};
	}
	return Link{.peer = {.subject = theirs.value().key, .proof = proof.value().proof},
	            .channel = {.keys = *keys, .sent = 0, .received = 0, .threads = self.piece_threads}};
}

// tells a peer the endpoint does not admit why, as the answer to its first call; a first call
// larger than a handshake frame is not read, as the peer holds no right
void refuse(Socket sock, Channel &channel, const std::string &reason){
	const TcpDirect::Deadline deadline = Clock::now() + HANDSHAKE_TIMEOUT;
	if (recv_frame(sock, deadline, MAX_HANDSHAKE_FRAME_BYTES).ok()){
		(void)send_frame(sock, channel.seal(encode_response({.error = "refused: " + reason})), deadline);
		net::shutdown(sock, net::Shutdown::write);
	}
}

// the addresses `addresses` gives for `peer`, asked under `mutex`
std::vector<PeerAddress> addresses_of(std::mutex &mutex, const TcpDirect::Addresses &addresses,
                                      const PeerId &peer){
	const std::scoped_lock lock(mutex);
	return addresses(peer);
}

}  // namespace

struct TcpDirect::Session{
	explicit Session(Socket connected) : sock(connected) {}
	Session(const Session &) = delete;
	Session &operator=(const Session &) = delete;
	~Session() { net::close(sock); }

	// takes the socket for one call, waiting no longer than `deadline`
	[[nodiscard]] bool take(Deadline deadline){
		std::unique_lock lock(mutex);
		// a wait that times out leaves `busy` set by the other caller
		const bool got = free.wait_until(lock, deadline, [this] { return !busy; });
		busy = true;
		return got;
	}

	void give_back(){
		const std::scoped_lock lock(mutex);
		busy = false;
		--users;
		free.notify_one();
	}

	Socket sock;
	Channel channel;
	bool relayed = false;
	Deadline upgrade_at;  // when a relayed session next tries a direct path, under sessions_mutex_
	// one call at a time on the socket: a flag under a mutex, as ThreadSanitizer cannot see a timed
	// mutex's timed lock; not a queue, nothing is handed over
	std::mutex mutex;
	std::condition_variable free;
	bool busy = false;
	std::atomic<size_t> users{0};  // calls that chose it and have not given it back
};

// an inbound call handed to the dispatcher, shared so a reader that stops waiting leaves it valid
struct TcpDirect::Job{
	Job(Credential caller, Request call, Deadline until)
		: from(std::move(caller)), request(std::move(call)), deadline(until) {}

	Credential from;
	Request request;
	Deadline deadline;  // after it, nobody waits for the answer
	// the request's share of the memory budget, given back once neither its session nor the
	// dispatcher holds the job, so a job queued after its caller gave up keeps it
	std::shared_ptr<const void> budget;
	// a mutex and condition variable, not a queue: one reply goes to one waiting reader
	std::mutex mutex;
	std::condition_variable done_cv;
	bool done = false;
	Result<Bytes> result{Error{"not answered yet"}};
};

Result<std::unique_ptr<TcpDirect>> TcpDirect::open(TcpEndpoint endpoint, Addresses addresses){
	const Result<Socket> listener = net::listen(endpoint.host, endpoint.port);
	if (!listener.ok()){
		return Error{"tcp_direct: " + listener.error().message};
	}
	return std::make_unique<TcpDirect>(Private{}, std::move(endpoint), std::move(addresses),
	                                   listener.value());
}

TcpDirect::TcpDirect(Private /*unused*/, TcpEndpoint endpoint, Addresses addresses, Socket listener)
	: endpoint_(std::move(endpoint)),
	  addresses_(std::move(addresses)),
	  listener_(listener),
	  port_(net::local_port(listener)),
	  jobs_(INBOUND_QUEUE_CALLS),
	  acceptor_([this] { accept_loop(); }){
	for (size_t i = 0; i < DISPATCH_THREADS; ++i){
		dispatchers_.emplace_back([this] { dispatch_loop(); });
	}
	if (endpoint_.relay_via.has_value()){
		standby_thread_ = std::thread([this] { standby_loop(); });
	}
}

// stops accepting, shuts inbound sessions down until their readers left, waits out the connect
// attempts, then lets the dispatchers finish what is queued
TcpDirect::~TcpDirect(){
	stopping_ = true;
	acceptor_.join();
	if (standby_thread_.joinable()){
		standby_thread_.join();
	}
	net::close(listener_);
	std::unique_lock lock(inbound_mutex_);
	std::ranges::for_each(standby_,
	                      [](const auto &entry) { std::ranges::for_each(entry.second, net::close); });
	while (!inbound_.empty() || racing_ > 0){
		std::ranges::for_each(inbound_, [](Socket sock) { net::shutdown(sock, net::Shutdown::both); });
		readers_done_.wait_for(lock, ACCEPT_POLL);
	}
	lock.unlock();
	jobs_.close();
	std::ranges::for_each(dispatchers_, [](std::thread &t) { t.join(); });
}

void TcpDirect::serve(Handler handler){
	const std::scoped_lock lock(handler_mutex_);
	handler_ = std::move(handler);
}

// polls with a short timeout, so shutdown needs no wake-up channel. An accept that fails on a ready
// socket (out of descriptors) leaves the connection queued, so the loop sleeps instead of spinning.
void TcpDirect::accept_loop(){
	while (!stopping_){
		const bool waiting = net::wait(listener_, net::Ready::read, Clock::now() + ACCEPT_POLL);
		const Socket sock = waiting ? net::accept(listener_) : Socket{};
		if (!sock.valid()){
			std::this_thread::sleep_for(waiting ? ACCEPT_POLL : std::chrono::milliseconds{0});
			continue;
		}
		adopt(sock);
	}
}

// serves `sock`, accepted or woken at a relay, as an inbound session. Over MAX_INBOUND_SESSIONS it
// is closed and counted; with MAX_PENDING_HANDSHAKES in their handshake, the oldest is shut down.
void TcpDirect::adopt(Socket sock){
	const std::scoped_lock lock(inbound_mutex_);
	if (inbound_.size() >= MAX_INBOUND_SESSIONS){
		net::close(sock);
		++refused_;
		return;
	}
	if (handshaking_.size() >= MAX_PENDING_HANDSHAKES){
		const auto oldest =
			std::ranges::min_element(handshaking_, {}, [](const auto &pending) { return pending.second; });
		net::shutdown(oldest->first, net::Shutdown::both);
		handshaking_.erase(oldest);
	}
	inbound_.insert(sock);
	handshaking_.emplace(sock, Clock::now() + HANDSHAKE_TIMEOUT);
	std::thread([this, sock] { read_loop(sock); }).detach();
}

// a relay request on inbound `sock`: a standby is parked, a connect takes the peer's newest standby,
// wakes both ends and copies bytes between them. A connect waits up to HANDSHAKE_TIMEOUT for the
// next standby, only for a peer that parked here before. Returns whether `sock` was parked, and so
// is no longer this reader's.
bool TcpDirect::relay(Socket sock, const RelayRequest &request){
	std::unique_lock lock(inbound_mutex_);
	handshaking_.erase(sock);
	if (request.op == RelayOp::standby){
		return park(sock, request);
	}
	const auto found = standby_.find(request.peer);
	const auto parked = [&] { return stopping_ || !found->second.empty(); };
	if (found != standby_.end()){
		readers_done_.wait_until(lock, Clock::now() + HANDSHAKE_TIMEOUT, parked);
	}
	// taken only while the sessions it adds stay within MAX_INBOUND_SESSIONS
	const bool none = found == standby_.end() || found->second.empty() || stopping_;
	const Socket other = none || inbound_.size() >= MAX_INBOUND_SESSIONS ? Socket{} : found->second.back();
	if (other.valid()){
		found->second.pop_back();
		inbound_.insert(other);  // shut down on destruction, as this reader's own socket is
	}
	lock.unlock();
	const Deadline deadline = Clock::now() + HANDSHAKE_TIMEOUT;
	if (other.valid() && send_frame(other, {}, deadline).ok() && send_frame(sock, {}, deadline).ok()){
		splice(sock, other, stopping_);
	}
	lock.lock();
	if (other.valid()){
		inbound_.erase(other);
		net::close(other);
	}
	return false;
}

// parks `sock`, under inbound_mutex_, if its standby is signed by its peer for this relay, still
// valid and later than the last one that peer parked, so one seen on the wire cannot be sent again
// to push the peer's own out; at most MAX_STANDBY per peer (the oldest closed) and
// MAX_INBOUND_SESSIONS in all
bool TcpDirect::park(Socket sock, const RelayRequest &request){
	const uint64_t now = wall_us();
	const uint64_t window = to_us(2 * STANDBY_REFRESH);
	size_t parked_in_all = 0;
	std::ranges::for_each(standby_, [&](const auto &entry) { parked_in_all += entry.second.size(); });
	std::erase_if(standby_until_, [now](const auto &last) { return last.second < now; });
	const auto last = standby_until_.find(request.peer);
	if (stopping_ || request.relay != endpoint_.self.public_key || request.until_us < now ||
	    request.until_us > now + window || parked_in_all >= MAX_INBOUND_SESSIONS ||
	    (last != standby_until_.end() && request.until_us <= last->second) ||
	    !signature_valid(request.peer, RELAY_DOMAIN, relay_message(request), request.signature)){
		return false;
	}
	standby_until_[request.peer] = request.until_us;
	inbound_.erase(sock);
	readers_done_.notify_all();
	std::deque<Socket> &parked = standby_[request.peer];
	parked.push_back(sock);
	if (parked.size() > MAX_STANDBY){
		net::close(parked.front());
		parked.pop_front();
	}
	return true;
}

// keeps one connection parked at relay_via, renewed every STANDBY_REFRESH, and serves each one the
// relay wakes as an inbound session; after a refusal it waits a poll interval
void TcpDirect::standby_loop(){
	while (!stopping_){
		RelayRequest request{.op = RelayOp::standby,
		                     .peer = endpoint_.self.public_key,
		                     .relay = endpoint_.relay_via.value_or(PeerId{}),
		                     .until_us = wall_us() + to_us(STANDBY_REFRESH)};
		request.signature = sign(endpoint_.self, RELAY_DOMAIN, relay_message(request));
		const Result<Socket> sock = dial(request.relay, request, Clock::now() + HANDSHAKE_TIMEOUT);
		if (sock.ok() && woken(sock.value(), Clock::now() + STANDBY_REFRESH)){
			adopt(sock.value());
			continue;
		}
		if (sock.ok()){
			net::close(sock.value());
		}
		std::this_thread::sleep_for(ACCEPT_POLL);
	}
}

// whether the relay woke the standby `sock` with an empty frame before `until`; polls, so a stop
// ends the wait
bool TcpDirect::woken(Socket sock, Deadline until) const{
	while (!stopping_ && Clock::now() < until){
		if (net::wait(sock, net::Ready::read, std::min(until, Clock::now() + ACCEPT_POLL))){
			return recv_frame(sock, Clock::now() + HANDSHAKE_TIMEOUT, 0).ok();
		}
	}
	return false;
}

// a socket to a direct address of `relay`, with `request` sent
Result<Socket> TcpDirect::dial(const PeerId &relay, const RelayRequest &request, Deadline deadline){
	const std::vector<PeerAddress> at = addresses_of(sessions_mutex_, addresses_, relay);
	const auto direct =
		std::ranges::find_if(at, [](const PeerAddress &a) { return a.kind != PathKind::relayed; });
	const Result<Socket> sock = direct == at.end()
	                                ? Result<Socket>(Error{"no direct address for relay " + short_hex(relay)})
	                                : net::connect(direct->host, direct->port, deadline);
	const Result<void> sent =
		sock.ok() ? send_frame(sock.value(), encode_relay(request), deadline) : Result<void>(sock.error());
	if (!sent.ok() && sock.ok()){
		net::close(sock.value());
	}
	return sent.ok() ? sock : Result<Socket>(sent.error());
}

// one inbound session. Its last act is to leave `inbound_` and close the socket under the mutex, so
// the descriptor is not reused by a new session while the destructor still tracks it.
void TcpDirect::read_loop(Socket sock){
	const Result<Bytes> first = recv_frame(sock, Clock::now() + HANDSHAKE_TIMEOUT, MAX_HANDSHAKE_FRAME_BYTES);
	const Result<RelayRequest> asked = first.ok() && endpoint_.relays
	                                       ? decode_relay(first.value())
	                                       : Result<RelayRequest>(Error{"not a relay request"});
	if (!asked.ok()){
		serve_session(sock, first);
	} else if (relay(sock, asked.value())){
		return;
	}
	const std::scoped_lock lock(inbound_mutex_);
	inbound_.erase(sock);
	net::close(sock);
	readers_done_.notify_all();
}

// the session that `hello`, the first frame on inbound `sock`, opens; a key the endpoint does not
// admit is refused before it can send a call
void TcpDirect::serve_session(Socket sock, const Result<Bytes> &hello){
	Result<Link> from = handshake(sock, endpoint_, Clock::now() + HANDSHAKE_TIMEOUT, &hello);
	{
		const std::scoped_lock lock(inbound_mutex_);
		handshaking_.erase(sock);
	}
	const Result<void> admitted =
		from.ok() && endpoint_.admit ? endpoint_.admit(from.value().peer) : Result<void>{};
	refused_ += from.ok() && admitted.ok() ? 0 : 1;
	if (from.ok() && admitted.ok()){
		serve_calls(sock, from.value());
	} else if (from.ok()){
		refuse(sock, from.value().channel, admitted.error().message);
	}
}

// answers requests in turn until the session closes, idles out, or sends a malformed frame or one
// there is no memory for; a request holds twice its size (frame and decoded) until answered
void TcpDirect::serve_calls(Socket sock, Link &from){
	while (!stopping_){
		// a session that closed or idled out is not a refusal; a frame too large, or one this
		// endpoint has no memory for, is
		const Result<uint32_t> size = recv_length(sock, Clock::now() + SESSION_IDLE_TIMEOUT, UINT32_MAX);
		const bool fits = size.ok() && size.value() <= MAX_FRAME_BYTES;
		const uint64_t held = fits ? 2 * uint64_t{size.value()} : 0;
		if (!fits || !reserve(held)){
			refused_ += size.ok() ? 1 : 0;
			return;
		}
		const std::shared_ptr<const void> budget(nullptr, [this, held](const void *) { release(held); });
		if (!serve_one(sock, from, size.value(), budget)){
			return;
		}
	}
}

// reads one request of `size` bytes and sends its answer; an answer there is no memory for is
// replaced by an error
bool TcpDirect::serve_one(Socket sock, Link &from, uint32_t size, const std::shared_ptr<const void> &budget){
	Result<Bytes> sealed = recv_body(sock, size, Clock::now() + transfer_timeout(size));
	Result<Bytes> frame = sealed.ok() ? from.channel.open(std::move(sealed).value()) : sealed;
	const bool opened = frame.ok();
	Result<Request> request =
		opened ? decode_request(std::move(frame).value()) : Result<Request>(frame.error());
	if (!request.ok()){
		refused_ += opened ? 1 : 0;
		return false;
	}
	Response response = answer(from.peer, std::move(request).value(), budget);
	const uint64_t held = 2 * response.payload.size();
	const bool kept = reserve(held);
	if (!kept){
		response = Response{.ok = false, .payload = {}, .error = "no memory left for the answer"};
	}
	const Bytes encoded = from.channel.seal(encode_response(response));
	response = {};
	const bool sent = send_frame(sock, encoded, Clock::now() + transfer_timeout(encoded.size())).ok();
	release(kept ? held : 0);
	return sent;
}

// takes `bytes` of the endpoint's memory budget, or nothing if they do not fit
bool TcpDirect::reserve(uint64_t bytes){
	uint64_t held = held_bytes_.load();
	while (held + bytes <= endpoint_.memory_bytes){
		if (held_bytes_.compare_exchange_weak(held, held + bytes)){
			return true;
		}
	}
	return false;
}

// hands one request to the dispatcher and waits for its answer until its transfer_timeout; a job
// queued past it is skipped. A chained put or indirect probe calls other peers, so it runs on this
// reader instead: in a shared pool crossing chains took every thread (Architecture §12.2).
Response TcpDirect::answer(const Credential &from, Request request, std::shared_ptr<const void> budget){
	if (request.type == FrameType::shard_put_chain || request.type == FrameType::probe_request){
		return response_of(run(from, request));
	}
	const Deadline deadline = Clock::now() + transfer_timeout(request.payload.size());
	auto job = std::make_shared<Job>(from, std::move(request), deadline);
	job->budget = std::move(budget);
	std::shared_ptr<Job> queued = job;
	const bool queued_in_time = jobs_.push(queued, deadline);
	std::unique_lock wait(job->mutex);
	if (!queued_in_time || !job->done_cv.wait_until(wait, deadline, [&] { return job->done; })){
		return Response{.ok = false, .payload = {}, .error = "the handler did not answer in time"};
	}
	return response_of(std::move(job->result));
}

// the handler's answer to one request
Result<Bytes> TcpDirect::run(const Credential &from, const Request &request){
	std::unique_lock serving(handler_mutex_);
	const Handler handler = handler_;
	serving.unlock();
	return handler
	           ? handler(from, request.type, request.payload)
	           : Result<Bytes>(Error{"peer " + short_hex(endpoint_.self.public_key) + " serves no calls"});
}

// runs each job's handler in turn; a job past its deadline is answered without it
void TcpDirect::dispatch_loop(){
	while (!jobs_.drained()){
		const std::optional<std::shared_ptr<Job>> job = jobs_.pop(Clock::now() + ACCEPT_POLL);
		if (!job){
			continue;
		}
		Job &j = **job;
		Result<Bytes> result =
			Clock::now() < j.deadline ? run(j.from, j.request) : Error{"the call expired before it ran"};
		const std::scoped_lock lock(j.mutex);
		j.result = std::move(result);
		j.done = true;
		j.done_cv.notify_one();
	}
}

// a session with `peer` itself over one path; through a relay, the relay must answer before the
// handshake starts
TcpDirect::SessionResult TcpDirect::attempt(const PeerId &peer, const PeerAddress &path, Deadline deadline){
	const bool relayed = path.kind == PathKind::relayed;
	Result<Socket> sock =
		relayed ? dial(path.relay, {.op = RelayOp::connect, .peer = peer, .relay = path.relay}, deadline)
				: net::connect(path.host, path.port, deadline);
	if (sock.ok() && relayed && !recv_frame(sock.value(), deadline, 0).ok()){
		net::close(sock.value());
		sock = Error{"relay " + short_hex(path.relay) + " has no session of the peer parked"};
	}
	const auto session = sock.ok() ? std::make_shared<Session>(sock.value()) : nullptr;
	const Result<Link> remote =
		session ? handshake(session->sock, endpoint_, deadline, nullptr) : Result<Link>(sock.error());
	if (!remote.ok() || remote.value().peer.subject != peer){
		return Error{remote.ok() ? "peer " + short_hex(remote.value().peer.subject) + " answered instead"
		                         : remote.error().message};
	}
	session->channel = remote.value().channel;
	session->relayed = relayed;
	session->upgrade_at = Clock::now() + endpoint_.upgrade_every;
	return session;
}

// tries every path to `peer` at once, each for at most CONNECT_ATTEMPT_TIMEOUT, and keeps the
// first that completes a handshake (ICE, Happy Eyeballs); a lone path runs on the caller's thread
TcpDirect::SessionResult TcpDirect::connect(const PeerId &peer, Deadline deadline, bool direct_only){
	std::vector<PeerAddress> paths = addresses_of(sessions_mutex_, addresses_, peer);
	std::erase_if(paths, [&](const auto &a) { return direct_only && a.kind == PathKind::relayed; });
	const Deadline until = std::min(deadline, Clock::now() + CONNECT_ATTEMPT_TIMEOUT);
	if (paths.size() == 1){
		return attempt(peer, paths.front(), until);
	}
	// the losers stay queued, and are closed when the last attempt ends and frees the queue
	using Outcome = std::optional<SessionResult>;
	const auto outcomes = std::make_shared<BoundedQueue<Outcome>>(paths.size() + 1);
	for (const PeerAddress &path : paths){
		++racing_;
		std::thread([this, outcomes, peer, path, until]{
			Outcome got = attempt(peer, path, until);
			(void)outcomes->push(got, until);
			--racing_;
		}).detach();
	}
	SessionResult best = Error{paths.empty() ? "no address known" : "no path answered in time"};
	for (size_t i = 0; i < paths.size() && !best.ok(); ++i){
		best = outcomes->pop(until).value_or(Outcome{}).value_or(best);
	}
	return best;
}

// the relay of `peer`'s session or, with none, of its relayed path if it has one
std::optional<PeerId> TcpDirect::relay_of(const PeerId &peer){
	const std::vector<PeerAddress> at = addresses_of(sessions_mutex_, addresses_, peer);
	const auto relayed = std::ranges::find(at, PathKind::relayed, &PeerAddress::kind);
	const std::scoped_lock lock(sessions_mutex_);
	const auto session = sessions_.find(peer);
	const bool direct = session != sessions_.end() && !session->second->relayed;
	return direct || relayed == at.end() ? std::optional<PeerId>{} : relayed->relay;
}

// the peer's least used session, counted as used once more; while all are in use one more is
// opened, up to sessions_per_peer, so crossing chained puts cannot wait on each other. A relayed
// session tries a direct path every upgrade_every, and a direct one replaces it for later calls.
// One connect per peer at a time, as a relayed peer parks one connection: the callers that waited
// then find its session, or give up at their own deadline.
TcpDirect::SessionResult TcpDirect::session_to(const PeerId &peer, Deadline deadline){
	std::unique_lock lock(sessions_mutex_);
	if (!connected_.wait_until(lock, deadline, [&] { return !connecting_.contains(peer); })){
		return Error{"another connect to this peer did not end in time"};
	}
	const auto [first, last] = sessions_.equal_range(peer);
	const auto least = std::min_element(
		first, last, [](const auto &a, const auto &b) { return a.second->users < b.second->users; });
	const std::shared_ptr<Session> cached = least != last ? least->second : nullptr;
	const bool more = cached && cached->users > 0 &&
	                  static_cast<size_t>(std::distance(first, last)) < endpoint_.sessions_per_peer;
	const bool upgrade = cached && cached->relayed && Clock::now() >= cached->upgrade_at;
	if (cached && !more && !upgrade){
		++cached->users;
		return cached;
	}
	connecting_.insert(peer);
	lock.unlock();
	SessionResult fresh = connect(peer, deadline, upgrade);
	lock.lock();
	connecting_.erase(peer);
	connected_.notify_all();
	if (!fresh.ok() && upgrade){
		cached->upgrade_at = Clock::now() + endpoint_.upgrade_every;
	}
	if (!fresh.ok() && cached){
		++cached->users;
		return cached;
	}
	if (fresh.ok() && !fresh.value()->relayed){
		std::erase_if(sessions_, [&](const auto &s) { return s.first == peer && s.second->relayed; });
	}
	if (fresh.ok()){
		++fresh.value()->users;
		sessions_.emplace(peer, fresh.value());
	}
	return fresh;
}

// also shuts the socket down, so callers holding the session fail at once instead of reading a
// reply left over from the failed call
void TcpDirect::drop(const PeerId &peer, const std::shared_ptr<Session> &session){
	net::shutdown(session->sock, net::Shutdown::both);
	const std::scoped_lock lock(sessions_mutex_);
	const auto [first, last] = sessions_.equal_range(peer);
	const auto it = std::find_if(first, last, [&](const auto &s) { return s.second == session; });
	if (it != last){
		sessions_.erase(it);
	}
}

// a session that fails is dropped and the call tried again on a new one, as the peer may have
// restarted; a refusal by the handler keeps the session
Result<Bytes> TcpDirect::call(const Call &call){
	const Deadline deadline = Clock::now() + (call.timeout.count() > 0 ? call.timeout : RPC_TIMEOUT);
	const std::string who = "tcp_direct: peer " + short_hex(call.to) + ": ";
	std::string failure;
	for (int attempt = 0; attempt < CALL_ATTEMPTS && (attempt == 0 || Clock::now() < deadline); ++attempt){
		const SessionResult session = session_to(call.to, deadline);
		if (!session.ok()){
			return Error{who + session.error().message};
		}
		if (!session.value()->take(deadline)){
			--session.value()->users;
			return Error{who + "the session stayed busy past the deadline"};
		}
		Channel &channel = session.value()->channel;
		Result<Bytes> frame =
			exchange(session.value()->sock, channel.seal(encode_request(call.type, call.payload)), deadline,
		             MAX_FRAME_BYTES);
		Result<Bytes> opened = frame.ok() ? channel.open(std::move(frame).value()) : frame;
		Result<Response> response =
			opened.ok() ? decode_response(std::move(opened).value()) : Result<Response>(opened.error());
		// dropped before it is given back, so no waiting caller reads this call's late reply or
		// writes after its half-sent request
		if (!response.ok()){
			drop(call.to, session.value());
		}
		session.value()->give_back();
		if (response.ok()){
			return response.value().ok ? Result<Bytes>(std::move(response.value().payload))
			                           : Result<Bytes>(Error{who + response.value().error});
		}
		failure += (failure.empty() ? "" : "; then ") + response.error().message;
	}
	return Error{who + failure};
}

}  // namespace gfs
