// implementations that refuse or lie, to drive the engine's error paths
// each names itself in its error, so a test can check the engine passed the failure on
#pragma once

#include <algorithm>
#include <string>
#include <vector>

#include "cipher/api.hpp"
#include "codec/api.hpp"
#include "control/local_store/local_store.hpp"
#include "redundancy/api.hpp"
#include "routing/api.hpp"

namespace gfs::test{

// encodes as the identity (unless told to refuse), never decodes
class RefusingCodec final : public ICodec{
public:
	explicit RefusingCodec(bool refuse_encode) : refuse_encode_(refuse_encode) {}
	// not raw, whose bytes the engine takes as they are without asking the codec
	[[nodiscard]] CodecId id() const override { return CodecId::lz4; }
	[[nodiscard]] Result<Bytes> encode(ByteView in) override{
		if (refuse_encode_){
			return Error{"refusing codec: encode"};
		}
		return Bytes(in.begin(), in.end());
	}
	[[nodiscard]] Result<Bytes> decode(ByteView /*in*/, uint64_t /*max_bytes*/) override{
		return Error{"refusing codec: decode"};
	}

private:
	bool refuse_encode_;
};

// encodes as the identity, but decodes to other bytes of the same length, as a buggy or
// malicious codec might
class LyingCodec final : public ICodec{
public:
	[[nodiscard]] CodecId id() const override { return CodecId::lz4; }  // not raw, as RefusingCodec
	[[nodiscard]] Result<Bytes> encode(ByteView in) override { return Bytes(in.begin(), in.end()); }
	[[nodiscard]] Result<Bytes> decode(ByteView in, uint64_t /*max_bytes*/) override{
		Bytes out(in.begin(), in.end());
		if (!out.empty()){
			out[0] ^= std::byte{1};
		}
		return out;
	}
};

// seals as the identity (unless told to refuse), never opens
class RefusingCipher final : public ICipher{
public:
	explicit RefusingCipher(bool refuse_seal) : refuse_seal_(refuse_seal) {}
	[[nodiscard]] uint32_t overhead() const override { return 0; }
	[[nodiscard]] Result<SegmentKey> key_for(LayerId /*layer*/, ByteView plain, uint8_t /*codec*/) override{
		return SegmentKey{.key = {}, .wrapped = {}, .check = hash_bytes(plain)};
	}
	[[nodiscard]] Result<Bytes> unwrap(LayerId /*layer*/, ByteView /*wrapped*/) override { return Bytes{}; }
	[[nodiscard]] Result<Bytes> seal(ByteView /*key*/, uint32_t /*piece*/, ByteView plain) override{
		if (refuse_seal_){
			return Error{"refusing cipher: seal"};
		}
		return Bytes(plain.begin(), plain.end());
	}
	[[nodiscard]] Result<Bytes> open(ByteView /*key*/, uint32_t /*piece*/, ByteView /*sealed*/) override{
		return Error{"refusing cipher: open"};
	}

private:
	bool refuse_seal_;
};

class RefusingRedundancy final : public IRedundancyScheme{
public:
	[[nodiscard]] uint32_t unit_count() const override { return 1; }
	[[nodiscard]] uint32_t required_units() const override { return 1; }
	[[nodiscard]] bool replicates() const override { return false; }
	[[nodiscard]] uint64_t slice_bytes(uint64_t segment_bytes) const override { return segment_bytes; }
	[[nodiscard]] Result<std::vector<Bytes>> encode(ByteView /*segment*/) const override{
		return Error{"refusing redundancy: encode"};
	}
	[[nodiscard]] Result<Bytes> decode(std::span<const std::optional<Bytes>> /*units*/,
	                                   uint64_t /*segment_bytes*/) const override{
		return Error{"refusing redundancy: decode"};
	}
};

class RefusingRouter final : public ISourceRouter{
public:
	[[nodiscard]] Result<PeerId> choose(std::span<const PeerId> /*candidates*/, uint64_t /*bytes*/) override{
		return Error{"refusing router: choose"};
	}
	void observe(const TransferSample & /*sample*/) override {}
};

// a LocalStore that fails get, put or scan on demand, for keys starting with `only` (every key
// while it is empty), after `spared` such calls succeeded, to reach the error paths of what keeps
// records in it; reads of those keys are marked incomplete, as from too few keepers
class FlakyControl final : public IControlPlaneBackend{
public:
	// it keeps the layout it is told, as a quorum store does, for a test to look at
	[[nodiscard]] Topology layout() const override { return published; }
	[[nodiscard]] Result<void> publish_layout(const Topology &next) override{
		published = next;
		return {};
	}
	[[nodiscard]] Result<Versioned> get(ByteView key) override{
		if (fails(fail_get, key)){
			return Error{"flaky control: get"};
		}
		Result<Versioned> read = store.get(key);
		if (read.ok() && incomplete && matches(key)){
			read.value().complete = false;
		}
		return read;
	}
	[[nodiscard]] Result<void> put(ByteView key, ByteView value, ByteView context) override{
		return fails(fail_put, key) ? Result<void>(Error{"flaky control: put"})
		                            : store.put(key, value, context);
	}
	// a scan reads each record as a get would: it fails where that get fails
	[[nodiscard]] Result<Scan> scan(const ScanFrom &from) override{
		if (fails(fail_scan, from.prefix)){
			return Error{"flaky control: scan"};
		}
		Result<Scan> listed = store.scan(from);
		for (Scanned &at : listed.value().records){
			if (fails(fail_get, at.key)){
				return Error{"flaky control: get"};
			}
			at.record.complete = !(incomplete && matches(at.key));
		}
		listed.value().complete = !(incomplete && matches(from.prefix));
		return listed;
	}

	bool fail_get = false;
	bool fail_put = false;
	bool fail_scan = false;
	bool incomplete = false;
	Topology published;
	std::string only;
	int spared = 0;
	LocalStore store;  // public too: a test double, all of it visible

private:
	[[nodiscard]] bool matches(ByteView key) const{
		const ByteView prefix = std::as_bytes(std::span(only));
		return key.size() >= prefix.size() && std::ranges::equal(key.first(prefix.size()), prefix);
	}
	[[nodiscard]] bool fails(bool failing, ByteView key){
		if (!failing || !matches(key)){
			return false;
		}
		return spared-- <= 0;
	}
};

}  // namespace gfs::test
