#include "transport/tcp_direct/session.hpp"

#include <algorithm>
#include <climits>
#include <iterator>
#include <string_view>
#include <utility>

#include "common/parallel.hpp"
#include "wire/bytes.hpp"

namespace gfs{

namespace{

constexpr uint8_t STATUS_OK = 0;
constexpr uint8_t STATUS_ERROR = 1;

Error malformed(std::string_view what, ByteView in){
	return Error{"session: malformed " + std::string(what) + " of " + std::to_string(in.size()) + " bytes"};
}

// the nonce of record `index` of `count` in frame `frame`: the frame's count, then the record's
// index and the number of records, so no record opens in another place or in a shortened frame
Nonce record_nonce(uint64_t frame, uint32_t index, uint32_t count){
	Nonce out = counter_nonce(frame);
	for (size_t i = 0; i < sizeof(uint32_t); ++i){
		out.at(sizeof(uint64_t) + i) = static_cast<uint8_t>(index >> (CHAR_BIT * i));
		out.at(sizeof(uint64_t) + sizeof(uint32_t) + i) = static_cast<uint8_t>(count >> (CHAR_BIT * i));
	}
	return out;
}

// the records of a frame of `size` plain bytes, one for an empty frame
uint32_t records_of(uint64_t size){
	return static_cast<uint32_t>(
		std::max<uint64_t>(1, (size + SESSION_RECORD_BYTES - 1) / SESSION_RECORD_BYTES));
}

// record `i` of the `size` plain bytes at the start of `frame`, and its tag after them
InPlace record_in(std::span<std::byte> frame, uint64_t size, uint64_t i){
	const uint64_t at = i * SESSION_RECORD_BYTES;
	return {.data = frame.subspan(at, std::min(SESSION_RECORD_BYTES, size - at)),
	        .tag = frame.subspan(size + i * AEGIS_TAG_SIZE, AEGIS_TAG_SIZE)};
}

}  // namespace

Bytes relay_message(const RelayRequest &request){
	Bytes out;
	Writer w(out);
	w.u32(RELAY_MAGIC);
	w.u8(static_cast<uint8_t>(request.op));
	w.fixed(view(request.peer.bytes));
	w.fixed(view(request.relay.bytes));
	w.u64(request.until_us);
	return out;
}

Bytes encode_relay(const RelayRequest &request){
	Bytes out = relay_message(request);
	Writer(out).fixed(view(request.signature));
	return out;
}

Result<RelayRequest> decode_relay(ByteView in){
	Reader r(in);
	RelayRequest out;
	const uint32_t magic = r.u32();
	const uint8_t op = r.u8();
	r.fill(out.peer.bytes);
	r.fill(out.relay.bytes);
	out.until_us = r.u64();
	r.fill(out.signature);
	if (!r.at_end() || magic != RELAY_MAGIC || op < 1 || op > 2){
		return malformed("relay request", in);
	}
	out.op = static_cast<RelayOp>(op);
	return out;
}

Bytes encode_hello(const Hello &hello){
	Bytes out;
	Writer w(out);
	w.u32(SESSION_MAGIC);
	w.u8(SESSION_VERSION);
	w.fixed(view(hello.key.bytes));
	w.fixed(view(hello.nonce));
	w.fixed(view(hello.exchange));
	return out;
}

Result<Hello> decode_hello(ByteView in){
	Reader r(in);
	Hello hello;
	const uint32_t magic = r.u32();
	const uint8_t version = r.u8();
	r.fill(hello.key.bytes);
	r.fill(hello.nonce);
	r.fill(hello.exchange);
	if (!r.at_end() || magic != SESSION_MAGIC){
		return malformed("hello", in);
	}
	if (version != SESSION_VERSION){
		return Error{"session: peer speaks version " + std::to_string(version) + ", this is " +
		             std::to_string(SESSION_VERSION)};
	}
	return hello;
}

Bytes Channel::seal(Bytes frame){
	const uint64_t size = frame.size();
	const uint32_t count = records_of(size);
	const uint64_t n = sent++;
	frame.resize(size + uint64_t{count} * AEGIS_TAG_SIZE);
	for_each_parallel(count, threads, [&](size_t i){
		aead_seal_in_place(Aead::aegis, keys.send, record_nonce(n, static_cast<uint32_t>(i), count),
		                   record_in(frame, size, i));
	});
	return frame;
}

// the frame's size gives its records, the last one maybe shorter; a frame whose records do not all
// open is refused whole
Result<Bytes> Channel::open(Bytes sealed){
	constexpr uint64_t SEALED_RECORD = SESSION_RECORD_BYTES + AEGIS_TAG_SIZE;
	const uint64_t n = received++;
	const auto count = static_cast<uint32_t>((sealed.size() + SEALED_RECORD - 1) / SEALED_RECORD);
	const uint64_t tags = uint64_t{count} * AEGIS_TAG_SIZE;
	const uint64_t size = sealed.size() - std::min<uint64_t>(sealed.size(), tags);
	std::vector<uint8_t> opened(count, 0);  // one byte per record, each written by its own thread
	if (count > 0 && sealed.size() >= tags && records_of(size) == count){
		for_each_parallel(count, threads, [&](size_t i){
			const Nonce nonce = record_nonce(n, static_cast<uint32_t>(i), count);
			const bool ok = aead_open_in_place(Aead::aegis, keys.receive, nonce, record_in(sealed, size, i));
			opened[i] = ok ? 1 : 0;
		});
	}
	if (count == 0 || std::ranges::count(opened, 1) != count){
		return Error{"session: a frame does not open under the session's key"};
	}
	sealed.resize(size);
	return sealed;
}

Bytes transcript(Side side, const Hello &mine, const Hello &theirs){
	Bytes out{static_cast<std::byte>(side)};
	std::ranges::copy(encode_hello(mine), std::back_inserter(out));
	std::ranges::copy(encode_hello(theirs), std::back_inserter(out));
	return out;
}

Bytes encode_auth(const Auth &auth){
	Bytes out;
	Writer w(out);
	w.fixed(view(auth.signature));
	w.blob(auth.proof);
	return out;
}

Result<Auth> decode_auth(ByteView in){
	Reader r(in);
	Auth auth;
	r.fill(auth.signature);
	const ByteView proof = r.blob(MAX_PROOF_BYTES);
	auth.proof.assign(proof.begin(), proof.end());
	return r.at_end() ? Result<Auth>(std::move(auth)) : malformed("auth", in);
}

// with room for the tags of its records, so it is sealed where it is
Bytes encode_request(FrameType type, ByteView payload){
	Bytes out;
	out.reserve(1 + payload.size() + uint64_t{records_of(1 + payload.size())} * AEGIS_TAG_SIZE);
	Writer w(out);
	w.u8(static_cast<uint8_t>(type));
	w.fixed(payload);
	return out;
}

Result<Request> decode_request(Bytes in){
	const uint8_t type = in.empty() ? 0 : std::to_integer<uint8_t>(in.front());
	if (type < static_cast<uint8_t>(FrameType::shard_put) || type > static_cast<uint8_t>(LAST_FRAME_TYPE)){
		return malformed("request", in);
	}
	in.erase(in.begin());
	return Request{.type = static_cast<FrameType>(type), .payload = std::move(in)};
}

// with room for the tags of its records, as a request
Bytes encode_response(const Response &response){
	Bytes out;
	const uint64_t size = 1 + (response.ok ? response.payload.size() : response.error.size());
	out.reserve(size + uint64_t{records_of(size)} * AEGIS_TAG_SIZE);
	Writer w(out);
	w.u8(response.ok ? STATUS_OK : STATUS_ERROR);
	w.fixed(response.ok ? ByteView(response.payload) : std::as_bytes(std::span(response.error)));
	return out;
}

Result<Response> decode_response(Bytes in){
	const uint8_t status = in.empty() ? STATUS_ERROR + 1 : std::to_integer<uint8_t>(in.front());
	if (status > STATUS_ERROR){
		return malformed("response", in);
	}
	in.erase(in.begin());
	Response response{.ok = status == STATUS_OK, .payload = {}, .error = {}};
	if (response.ok){
		response.payload = std::move(in);
	} else{
		response.error.assign(static_cast<const char *>(static_cast<const void *>(in.data())), in.size());
	}
	return response;
}

}  // namespace gfs
