// Rendezvous: signed member records on the keepers, under `member/<key in hex>` (Architecture
// §12.3, Syncthing, Nebula). Each reader keeps per key the newest record whose signature holds and
// whose chain grants a storage peer's rights (a keeper's, for one that says it keeps). Addresses
// are the inner discovery's, then the last refresh's. Thread-safe as the inner discovery is.
#pragma once

#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

#include "common/announcement.hpp"
#include "common/capability.hpp"
#include "common/crypto.hpp"
#include "common/result.hpp"
#include "discovery/api.hpp"

namespace gfs{

// wire: the id, three varint domains, a varint capacity, a keeper byte, a u8 address count and each
// address (kind byte, host blob, u32 port, relay id), a u64 timestamp, the chain as a blob and the
// signature over everything before it
[[nodiscard]] Bytes encode_announcement(const Announcement &a);
[[nodiscard]] Result<Announcement> decode_announcement(ByteView in);
[[nodiscard]] Announcement signed_by(Announcement a, const KeyPair &key);

// what rendezvous reaches the member records through, handed in by whoever builds it: the
// control plane's keys and values, and the identity backend's verdict on a member's chain
struct MemberRecords{
	// the values of every key under `prefix`, siblings too
	std::function<Result<std::vector<Bytes>>(ByteView prefix)> read;
	std::function<Result<void>(ByteView key, ByteView value)> write;  // replaces what it holds
	std::function<Result<void>(const Credential &who, LayerId layer, Capability capability)> authorize;
};

class Rendezvous final : public IPeerDiscovery{
public:
	Rendezvous(std::unique_ptr<IPeerDiscovery> inner, LayerId layer)
		: inner_(std::move(inner)), layer_(layer) {}

	[[nodiscard]] std::vector<PeerAddress> addresses(const PeerId &peer) const override;
	void learn(const PeerId &peer, const PeerAddress &address) override { inner_->learn(peer, address); }

	// stores `self`, which signed_by signed, as its member record
	[[nodiscard]] static Result<void> announce(const MemberRecords &records, const Announcement &self);
	// reads every member record, learns the addresses of those whose chain holds, and returns them
	[[nodiscard]] Result<std::vector<Announcement>> refresh(const MemberRecords &records);

private:
	std::unique_ptr<IPeerDiscovery> inner_;
	LayerId layer_;
	// a mutex, not a queue: refresh replaces the table that lookups read. Only the last refresh's
	// addresses, so one a member stopped announcing is no longer tried.
	mutable std::mutex mutex_;
	std::map<PeerId, std::vector<PeerAddress>> announced_;
};

}  // namespace gfs
