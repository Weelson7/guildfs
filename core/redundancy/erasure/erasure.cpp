#include "redundancy/erasure/erasure.hpp"

#include <algorithm>
#include <array>
#include <string>
#include <utility>

#include "common/assert.hpp"
#include "common/config.hpp"
#include "common/parallel.hpp"

namespace gfs{

namespace{

// GF(2^8) under x^8 + x^4 + x^3 + x^2 + 1 (POLY), by exp and log tables of the ORDER nonzero
// elements, each a power of x
constexpr size_t ELEMENTS = 256;
constexpr size_t ORDER = ELEMENTS - 1;
constexpr unsigned TOP_BIT = 0x80U;
constexpr unsigned POLY = 0x11dU;
constexpr uint64_t STRIDE = 64 * KiB;

struct Field{
	std::array<uint8_t, 2 * ORDER> exp{};
	std::array<uint8_t, ELEMENTS> log{};

	constexpr Field(){
		unsigned x = 1;
		for (size_t i = 0; i < ORDER; ++i){
			exp.at(i) = exp.at(i + ORDER) = static_cast<uint8_t>(x);
			log.at(x) = static_cast<uint8_t>(i);
			x = (x << 1U) ^ ((x & TOP_BIT) != 0 ? POLY : 0U);
		}
	}
	[[nodiscard]] constexpr uint8_t mul(uint8_t a, uint8_t b) const{
		return a == 0 || b == 0 ? 0 : exp.at(size_t{log.at(a)} + log.at(b));
	}
	[[nodiscard]] constexpr uint8_t inv(uint8_t a) const { return exp.at(ORDER - size_t{log.at(a)}); }
};

constexpr Field GF;

using Matrix = std::vector<std::vector<uint8_t>>;

// row `unit` of the encoding matrix: identity for a data unit, for parity the Cauchy row
// 1 / (unit + i), where unit >= k > i keeps the sum nonzero
std::vector<uint8_t> row(uint32_t k, uint32_t unit){
	std::vector<uint8_t> out(k, 0);
	for (uint32_t i = 0; i < k; ++i){
		out[i] = unit < k ? static_cast<uint8_t>(i == unit) : GF.inv(static_cast<uint8_t>(unit ^ i));
	}
	return out;
}

// out += c * in, byte by byte, through one multiplication table for c
void mul_add(uint8_t c, ByteView in, std::span<std::byte> out){
	if (c <= 1){  // nothing to add, or `in` as it is: all a read that lost no data unit does
		for (size_t i = 0; c == 1 && i < in.size(); ++i){
			out[i] ^= in[i];
		}
		return;
	}
	std::array<uint8_t, ELEMENTS> times{};
	for (unsigned v = 0; v < ELEMENTS; ++v){
		times.at(v) = GF.mul(c, static_cast<uint8_t>(v));
	}
	for (size_t i = 0; i < in.size(); ++i){
		out[i] ^= std::byte{times.at(std::to_integer<uint8_t>(in[i]))};
	}
}

// inverse of square invertible `a`, by Gauss-Jordan elimination beside the identity
Matrix inverse(Matrix a){
	const size_t n = a.size();
	for (size_t i = 0; i < n; ++i){
		a[i].resize(2 * n, 0);
		a[i][n + i] = 1;
	}
	for (size_t col = 0; col < n; ++col){
		const auto pivot = std::find_if(a.begin() + static_cast<std::ptrdiff_t>(col), a.end(),
		                                [col](const std::vector<uint8_t> &r) { return r[col] != 0; });
		GFS_ASSERT(pivot != a.end(), "a Cauchy submatrix is invertible");
		std::swap(a[col], *pivot);
		const uint8_t scale = GF.inv(a[col][col]);
		std::ranges::transform(a[col], a[col].begin(), [scale](uint8_t v) { return GF.mul(v, scale); });
		for (size_t r = 0; r < n; ++r){
			const uint8_t f = r == col ? 0 : a[r][col];
			for (size_t j = 0; j < 2 * n && f != 0; ++j){
				a[r][j] ^= GF.mul(f, a[col][j]);
			}
		}
	}
	std::ranges::for_each(
		a, [n](std::vector<uint8_t> &r) { r.erase(r.begin(), r.begin() + static_cast<std::ptrdiff_t>(n)); });
	return a;
}

// out[i] += the sum over r of rows[i][r] * in[r], STRIDE bytes at a time on PIECE_THREADS threads,
// so what a thread combines stays in its cache
void combine(const Matrix &rows, std::span<const ByteView> in, std::span<const std::span<std::byte>> out){
	const uint64_t size = in.front().size();
	for_each_parallel((size + STRIDE - 1) / STRIDE, PIECE_THREADS, [&](size_t n){
		const uint64_t at = n * STRIDE;
		const uint64_t length = std::min(STRIDE, size - at);
		for (size_t i = 0; i < out.size(); ++i){
			for (size_t r = 0; r < in.size(); ++r){
				mul_add(rows[i][r], in[r].subspan(at, length), out[i].subspan(at, length));
			}
		}
	});
}

}  // namespace

Result<std::vector<Bytes>> ErasureScheme::encode(ByteView segment) const{
	const uint64_t shard = slice_bytes(segment.size());
	std::vector<Bytes> units(k_ + m_);
	// each data unit takes its slice, and each parity unit its zeros, on a thread of its own
	for_each_parallel(units.size(), shard > STRIDE ? units.size() : 1, [&](size_t i){
		const uint64_t at = std::min<uint64_t>(i * shard, segment.size());
		const ByteView part =
			segment.subspan(at, i < k_ ? std::min<uint64_t>(shard, segment.size() - at) : 0);
		units[i].assign(part.begin(), part.end());
		units[i].resize(shard);
	});
	const std::vector<ByteView> data(units.begin(), units.begin() + k_);
	const std::vector<std::span<std::byte>> parity(units.begin() + k_, units.end());
	Matrix rows;
	for (uint32_t j = k_; j < k_ + m_; ++j){
		rows.push_back(row(k_, j));
	}
	combine(rows, data, parity);
	return units;
}

// takes the first k units of the right size, the data is the inverse of their rows times them
Result<Bytes> ErasureScheme::decode(std::span<const std::optional<Bytes>> units,
                                    uint64_t segment_bytes) const{
	const uint64_t shard = slice_bytes(segment_bytes);
	std::vector<uint32_t> have;
	std::vector<ByteView> data;
	for (uint32_t u = 0; u < units.size() && have.size() < k_; ++u){
		const std::optional<Bytes> &unit = units[u];
		if (unit.has_value() && unit->size() == shard){
			have.push_back(u);
			data.emplace_back(*unit);
		}
	}
	if (units.size() != k_ + m_ || have.size() < k_){
		return Error{"erasure: " + std::to_string(have.size()) + " of " + std::to_string(k_) +
		             " needed units of " + std::to_string(units.size()) + " slots"};
	}
	Matrix rows(k_);
	std::ranges::transform(have, rows.begin(), [&](uint32_t u) { return row(k_, u); });
	const Matrix inv = inverse(std::move(rows));
	Bytes out(k_ * shard);
	std::vector<std::span<std::byte>> slices;
	for (uint32_t i = 0; i < k_; ++i){
		slices.push_back(std::span(out).subspan(i * shard, shard));
	}
	combine(inv, data, slices);
	out.resize(segment_bytes);
	return out;
}

}  // namespace gfs
