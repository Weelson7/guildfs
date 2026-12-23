// messages of a TcpDirect session, each one frame of a u32 length then the body (Architecture
// §12.2): a Hello and an Auth each way, then sealed requests and responses. Auth signs the side and
// both hellos, so it cannot be replayed as the other end's and a relay cannot swap exchange keys.
// Every decoder accepts hostile input. Stateless but for a Channel, used by one thread at a time.
#pragma once

#include <array>
#include <cstdint>
#include <string>

#include "common/crypto.hpp"
#include "common/result.hpp"
#include "transport/api.hpp"

namespace gfs{

struct Hello{
	PeerId key;
	std::array<uint8_t, SESSION_NONCE_SIZE> nonce{};
	std::array<uint8_t, ID_SIZE> exchange{};
};

// the keys of a session and the frames sealed each way so far. A frame is sealed in place, in
// records of SESSION_RECORD_BYTES on several threads, each nonce the frame's count, the record's
// index and the record count, the tags after the frame: a record replayed, dropped, reordered or
// changed does not open.
struct Channel{
	SessionKeys keys;
	uint64_t sent = 0;
	uint64_t received = 0;
	size_t threads = PIECE_THREADS;  // seal or open a frame's records at once

	[[nodiscard]] Bytes seal(Bytes frame);
	[[nodiscard]] Result<Bytes> open(Bytes sealed);
};

// what a handshake establishes: who the other end is, and the channel to it
struct Link{
	Credential peer;
	Channel channel;
};

struct Auth{
	Signature signature{};
	Bytes proof;  // the sender's certificate chain, opaque here
};

struct Request{
	FrameType type = FrameType::shard_get;
	Bytes payload;
};

struct Response{
	bool ok = false;
	// NOLINTNEXTLINE(readability-redundant-member-init): GCC's -Wmissing-field-initializers needs it
	Bytes payload{};    // when ok
	std::string error;  // otherwise
};

// relay request, sent to a relay in place of a hello (Architecture §12.4): `standby` parks a
// connection of `peer`, its sender, and `connect` asks for one. A standby is signed by `peer` for this
// `relay` until `until_us` (wall clock), so nobody parks in its name; a connect is not, as the
// end to end handshake decides who talks. Wire: magic, op, peer, relay, until_us, signature.
enum class RelayOp : uint8_t { standby = 1, connect = 2 };

struct RelayRequest{
	RelayOp op = RelayOp::connect;
	PeerId peer;
	PeerId relay;
	uint64_t until_us = 0;
	Signature signature{};
};

// what a standby's signature covers: everything in the request but the signature
[[nodiscard]] Bytes relay_message(const RelayRequest &request);

[[nodiscard]] Bytes encode_relay(const RelayRequest &request);
[[nodiscard]] Result<RelayRequest> decode_relay(ByteView in);

[[nodiscard]] Bytes encode_hello(const Hello &hello);
[[nodiscard]] Result<Hello> decode_hello(ByteView in);

// byte values are signed: append only, never renumber
enum class Side : uint8_t { initiator = 1, responder = 2 };

// what `side`, which sent `mine` and received `theirs`, signs
[[nodiscard]] Bytes transcript(Side side, const Hello &mine, const Hello &theirs);
[[nodiscard]] Bytes encode_auth(const Auth &auth);
[[nodiscard]] Result<Auth> decode_auth(ByteView in);

[[nodiscard]] Bytes encode_request(FrameType type, ByteView payload);
// the decoders keep the frame's buffer as the payload, so a unit is not copied once more
[[nodiscard]] Result<Request> decode_request(Bytes in);
[[nodiscard]] Bytes encode_response(const Response &response);
[[nodiscard]] Result<Response> decode_response(Bytes in);

}  // namespace gfs
