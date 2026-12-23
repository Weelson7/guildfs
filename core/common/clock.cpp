#include "common/clock.hpp"

#include <chrono>

#include "common/config.hpp"

namespace gfs{

uint64_t mono_ns(){
	const auto since_epoch = std::chrono::steady_clock::now().time_since_epoch();
	return static_cast<uint64_t>(std::chrono::nanoseconds{since_epoch}.count());
}

std::chrono::milliseconds transfer_timeout(uint64_t bytes){
	const std::chrono::seconds transfer((bytes + MIN_TRANSFER_BYTES_PER_S - 1) / MIN_TRANSFER_BYTES_PER_S);
	return std::chrono::duration_cast<std::chrono::milliseconds>(RPC_TIMEOUT + transfer);
}

uint64_t wall_us(){
	const auto since_epoch = std::chrono::system_clock::now().time_since_epoch();
	return to_us(std::chrono::duration_cast<std::chrono::microseconds>(since_epoch));
}

}  // namespace gfs
