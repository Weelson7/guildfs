// streaming quantile with P-squared (Jain and Chlamtac, CACM 1985; Architecture §10.2): five
// markers, O(1) memory and time per sample; one owner thread
// once five samples are in, marker heights and positions are non-decreasing
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace gfs{

class P2Quantile{
public:
	explicit P2Quantile(double p);

	void add(double x);
	// the estimate; before five samples the nearest-rank quantile of those seen, 0 if none
	[[nodiscard]] double value() const;
	[[nodiscard]] uint64_t count() const { return count_; }

private:
	static constexpr size_t MARKERS = 5;

	void adjust(size_t i);
	[[nodiscard]] double parabolic(size_t i, double d) const;
	[[nodiscard]] double linear(size_t i, double d) const;

	double p_;
	uint64_t count_ = 0;
	std::array<double, MARKERS> height_{};
	std::array<double, MARKERS> position_{};
	std::array<double, MARKERS> desired_{};
	std::array<double, MARKERS> step_{};
};

}  // namespace gfs
