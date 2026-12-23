#include "routing/por/p2_quantile.hpp"

#include <algorithm>
#include <cmath>
#include <functional>
#include <numeric>
#include <span>

#include "common/assert.hpp"

namespace gfs{

// initial desired marker positions and their increments, from the P-squared paper
// NOLINTBEGIN(readability-magic-numbers)
P2Quantile::P2Quantile(double p)
	: p_(p),
	  desired_{1.0, 1.0 + 2.0 * p, 1.0 + 4.0 * p, 3.0 + 2.0 * p, 5.0},
	  step_{0.0, p / 2.0, p, (1.0 + p) / 2.0, 1.0}{
	GFS_ASSERT(p > 0.0 && p < 1.0, "quantile outside (0, 1)");
	std::iota(position_.begin(), position_.end(), 1.0);
}
// NOLINTEND(readability-magic-numbers)

void P2Quantile::add(double x){
	if (count_ < MARKERS){
		height_[count_++] = x;
		std::sort(height_.begin(), height_.begin() + static_cast<std::ptrdiff_t>(count_));
		return;
	}
	++count_;
	size_t cell = 0;
	if (x < height_[0]){
		height_[0] = x;
	} else if (x >= height_[MARKERS - 1]){
		height_[MARKERS - 1] = x;
		cell = MARKERS - 2;
	} else{
		while (x >= height_[cell + 1]){
			++cell;
		}
	}
	std::ranges::for_each(std::span(position_).subspan(cell + 1), [](double &p) { p += 1.0; });
	std::ranges::transform(desired_, step_, desired_.begin(), std::plus<>());
	for (size_t i = 1; i + 1 < MARKERS; ++i){
		adjust(i);
	}
}

void P2Quantile::adjust(size_t i){
	const double d = desired_[i] - position_[i];
	if ((d >= 1.0 && position_[i + 1] - position_[i] > 1.0) ||
	    (d <= -1.0 && position_[i - 1] - position_[i] < -1.0)){
		const double sign = d > 0.0 ? 1.0 : -1.0;
		const double candidate = parabolic(i, sign);
		height_[i] = (height_[i - 1] < candidate && candidate < height_[i + 1]) ? candidate : linear(i, sign);
		position_[i] += sign;
	}
}

double P2Quantile::parabolic(size_t i, double d) const{
	const double below = position_[i] - position_[i - 1];
	const double above = position_[i + 1] - position_[i];
	return height_[i] + d / (position_[i + 1] - position_[i - 1]) *
	                        ((below + d) * (height_[i + 1] - height_[i]) / above +
	                         (above - d) * (height_[i] - height_[i - 1]) / below);
}

double P2Quantile::linear(size_t i, double d) const{
	const size_t j = d > 0.0 ? i + 1 : i - 1;
	return height_[i] + d * (height_[j] - height_[i]) / (position_[j] - position_[i]);
}

double P2Quantile::value() const{
	if (count_ >= MARKERS){
		return height_[2];
	}
	// with none seen, rank 0 reads height_[0], still 0
	const auto rank = static_cast<size_t>(std::ceil(p_ * static_cast<double>(count_)));
	return height_[std::max<size_t>(rank, 1) - 1];
}

}  // namespace gfs
