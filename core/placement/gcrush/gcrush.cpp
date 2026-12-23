#include "placement/gcrush/gcrush.hpp"

#include <algorithm>
#include <cmath>
#include <set>
#include <string>

namespace gfs{

namespace{

using Pool = std::vector<const PeerDescriptor *>;

// splitmix64's finaliser and golden-ratio increment (Steele et al., OOPSLA 2014), published constants
// NOLINTBEGIN(readability-magic-numbers)
constexpr uint64_t mix(uint64_t x){
	x ^= x >> 30U;
	x *= 0xbf58476d1ce4e5b9ULL;
	x ^= x >> 27U;
	x *= 0x94d049bb133111ebULL;
	return x ^ (x >> 31U);
}

constexpr uint64_t combine(uint64_t seed, uint64_t value){
	return mix(seed ^ mix(value + 0x9e3779b97f4a7c15ULL));
}
// NOLINTEND(readability-magic-numbers)

// straw2 (Architecture §7.2): ln(u) / w for u uniform in (0, 1], the largest wins, so a child wins
// with probability proportional to its weight
double straw2(uint64_t seed, uint64_t id, double weight){
	constexpr unsigned MANTISSA_BITS = 53;
	constexpr unsigned DROPPED_BITS = 64 - MANTISSA_BITS;
	const double u = static_cast<double>((combine(seed, id) >> DROPPED_BITS) + 1) *
	                 std::ldexp(1.0, -static_cast<int>(MANTISSA_BITS));
	return std::log(u) / weight;
}

bool same_prefix(const PeerDescriptor &a, const PeerDescriptor &b, size_t levels){
	return std::equal(a.domains.begin(), a.domains.begin() + static_cast<std::ptrdiff_t>(levels),
	                  b.domains.begin());
}

// level by level from the region down, keeps only peers in a domain no chosen unit uses yet, while
// such peers remain
void spread(Pool &pool, const Pool &chosen){
	for (size_t level = 1; level <= DOMAIN_LEVELS; ++level){
		auto used = [&](const PeerDescriptor *p){
			return std::ranges::any_of(chosen,
			                           [&](const PeerDescriptor *c) { return same_prefix(*c, *p, level); });
		};
		if (!std::ranges::all_of(pool, used)){
			std::erase_if(pool, used);
		}
	}
}

// one straw2 draw over every remaining peer: the same distribution as a descent through domains,
// but a new peer only takes units onto itself (decisions.md)
const PeerDescriptor *descend(Pool pool, uint64_t seed, const Pool &chosen){
	spread(pool, chosen);
	return *std::ranges::max_element(pool, {}, [seed](const PeerDescriptor *p){
		return straw2(seed, prefix64(p->id), p->capacity_weight);
	});
}

// alive peers with room and some weight, in id order so the result ignores the input's order
Pool candidates(const Topology &eligible, uint64_t unit_bytes){
	Pool pool;
	for (const PeerDescriptor &p : eligible.peers){
		if (p.alive && p.free_bytes >= unit_bytes && p.capacity_weight > 0.0){
			pool.push_back(&p);
		}
	}
	std::ranges::sort(pool, {}, &PeerDescriptor::id);
	return pool;
}

size_t regions(const Pool &pool){
	std::set<uint32_t> tops;
	std::ranges::for_each(pool, [&tops](const PeerDescriptor *p) { tops.insert(p->domains[0]); });
	return tops.size();
}

}  // namespace

Result<std::vector<PeerId>> Gcrush::place(const Topology &eligible, const PlacementRequest &request) const{
	const std::string segment = "gcrush: unit " + short_hex(request.seed);
	if (request.units == 0){
		return Error{segment + " requests 0 units"};
	}
	Pool pool = candidates(eligible, request.unit_bytes);
	if (pool.size() < request.units){
		return Error{segment + " needs " + std::to_string(request.units) + " peers, " +
		             std::to_string(pool.size()) + " are alive with room"};
	}
	// Critical needs a distinct region per unit (Architecture §7.3)
	if (request.storage_class == StorageClass::critical && regions(pool) < request.units){
		return Error{segment + " is Critical and needs " + std::to_string(request.units) +
		             " distinct regions, " + std::to_string(regions(pool)) +
		             " have room; a guild of fewer regions sets critical_replicas to what it has"};
	}
	Pool chosen;
	std::vector<PeerId> ids;
	for (uint32_t unit = 0; unit < request.units; ++unit){
		const PeerDescriptor *peer = descend(pool, combine(prefix64(request.seed), unit), chosen);
		std::erase(pool, peer);
		chosen.push_back(peer);
		ids.push_back(peer->id);
	}
	return ids;
}

}  // namespace gfs
