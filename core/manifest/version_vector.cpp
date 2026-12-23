#include "manifest/version_vector.hpp"

#include <algorithm>
#include <string>

#include "wire/bytes.hpp"

namespace gfs{

Result<void> VersionVector::raise(const PeerId &writer, uint64_t counter){
	if (counter == UINT64_MAX){
		return Error{"version vector counter of peer " + short_hex(writer) + " would be maximal"};
	}
	if (counter <= this->counter(writer)){
		return {};
	}
	if (!counters_.contains(writer) && counters_.size() >= MAX_VECTOR_ENTRIES){
		return Error{"version vector already holds " + std::to_string(MAX_VECTOR_ENTRIES) +
		             " writers; peer " + short_hex(writer) + " cannot join"};
	}
	counters_[writer] = counter;
	return {};
}

Result<void> VersionVector::merge(const VersionVector &other){
	const auto added = static_cast<size_t>(std::ranges::count_if(
		other.counters_, [this](const auto &entry) { return !counters_.contains(entry.first); }));
	if (counters_.size() + added > MAX_VECTOR_ENTRIES){
		return Error{"version vector merge would hold " + std::to_string(counters_.size() + added) +
		             " writers, more than " + std::to_string(MAX_VECTOR_ENTRIES)};
	}
	for (const auto &[writer, count] : other.counters_){
		counters_[writer] = std::max(counters_[writer], count);
	}
	return {};
}

uint64_t VersionVector::counter(const PeerId &writer) const{
	const auto it = counters_.find(writer);
	return it == counters_.end() ? 0 : it->second;
}

Bytes VersionVector::encode() const{
	Bytes out;
	Writer w(out);
	w.varint(counters_.size());
	for (const auto &[writer, count] : counters_){
		w.fixed(std::as_bytes(std::span(writer.bytes)));
		w.varint(count);
	}
	return out;
}

Result<VersionVector> VersionVector::decode(ByteView in){
	Reader r(in);
	const uint64_t count = r.varint();
	r.fail_unless(count <= MAX_VECTOR_ENTRIES);
	VersionVector v;
	for (uint64_t i = 0; i < count && r.ok(); ++i){
		PeerId writer;
		r.fill(writer.bytes);
		const uint64_t value = r.varint();
		r.fail_unless(value != 0 && value != UINT64_MAX && (i == 0 || v.counters_.rbegin()->first < writer));
		v.counters_.emplace(writer, value);
	}
	return r.at_end() ? Result<VersionVector>(std::move(v))
	                  : Result<VersionVector>(Error{"version vector malformed at byte " +
	                                                std::to_string(r.position()) + " of " +
	                                                std::to_string(in.size())});
}

}  // namespace gfs
