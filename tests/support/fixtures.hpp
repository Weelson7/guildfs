// deterministic ids, byte buffers and topologies for tests
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

#include "common/crypto.hpp"
#include "common/types.hpp"

namespace gfs::test{

inline PeerId peer(uint8_t n){
	PeerId id;
	id.bytes[0] = n;
	return id;
}

// a real Ed25519 key pair, the same for the same n
inline KeyPair keys(uint8_t n){
	std::array<uint8_t, SEED_SIZE> seed{};
	seed[0] = n;
	seed[SEED_SIZE - 1] = 0xA5;
	return key_pair_from_seed(seed);
}

// a well-mixed id per n, as a unit's content gives one
inline UnitId unit(uint32_t n){
	std::array<std::byte, sizeof(n)> b{};
	for (size_t i = 0; i < b.size(); ++i){
		b[i] = static_cast<std::byte>(n >> (8 * i));
	}
	return UnitId{.bytes = hash_bytes(b).bytes};
}

// distinct, non-constant bytes, so a truncation or reordering is always visible
inline Bytes pattern(size_t size, uint8_t seed = 0){
	Bytes out(size);
	for (size_t i = 0; i < size; ++i){
		out[i] = static_cast<std::byte>(static_cast<uint8_t>(i * 31U + seed));
	}
	return out;
}

inline Bytes text(std::string_view s){
	Bytes out;
	for (const char c : s){
		out.push_back(static_cast<std::byte>(c));
	}
	return out;
}

// peers 1..n, all alive, one per host, spread over `sites` sites
inline Topology topology(uint8_t n, uint64_t free_bytes, uint32_t sites = 1){
	Topology t;
	t.epoch = 1;
	for (uint8_t i = 1; i <= n; ++i){
		t.peers.push_back(PeerDescriptor{.id = peer(i),
		                                 .domains = {i % sites, 0, i},
		                                 .capacity_weight = 1.0,
		                                 .free_bytes = free_bytes,
		                                 .alive = true});
	}
	return t;
}

}  // namespace gfs::test
