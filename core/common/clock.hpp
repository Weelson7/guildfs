// clocks: the monotonic one for latencies and deadlines, the wall one dates certificates (§6.1)
// what checks validity takes a WallClock, so tests and the simulator inject time
// stateless and callable from any thread
#pragma once

#include <chrono>
#include <cstdint>
#include <functional>

namespace gfs{

// microseconds since the Unix epoch
using WallClock = std::function<uint64_t()>;
using MonoClock = std::function<std::chrono::steady_clock::time_point()>;

[[nodiscard]] uint64_t mono_ns();
[[nodiscard]] uint64_t wall_us();

// a span in whole microseconds, as wall_us counts them
[[nodiscard]] constexpr uint64_t to_us(std::chrono::microseconds span){
	return static_cast<uint64_t>(span.count());
}

// how long a call carrying `bytes` may take: RPC_TIMEOUT plus the bytes at MIN_TRANSFER_BYTES_PER_S
[[nodiscard]] std::chrono::milliseconds transfer_timeout(uint64_t bytes);

}  // namespace gfs
