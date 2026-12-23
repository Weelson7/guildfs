// BoundedQueue: at most `capacity` values between any number of producers and consumers
// push waits while full, which bounds a burst's memory; after close pushes fail and pop drains
// every wait ends by its deadline (Instructions §4)
// thread-safe: one mutex, two condition variables
#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <mutex>
#include <optional>
#include <utility>

#include "common/assert.hpp"

namespace gfs{

template <typename T>
class BoundedQueue{
public:
	using Deadline = std::chrono::steady_clock::time_point;

	explicit BoundedQueue(size_t capacity) : capacity_(capacity){
		GFS_ASSERT(capacity > 0, "a queue needs room for one value");
	}

	// false, `value` untouched, if the queue is closed or still full at `deadline`
	[[nodiscard]] bool push(T &value, Deadline deadline){
		std::unique_lock lock(mutex_);
		const auto room = [&] { return closed_ || values_.size() < capacity_; };
		if (!not_full_.wait_until(lock, deadline, room) || closed_){
			return false;
		}
		values_.push_back(std::move(value));
		lock.unlock();
		not_empty_.notify_one();
		return true;
	}

	// oldest value, or nullopt if none arrives by `deadline` or the queue is closed and empty
	[[nodiscard]] std::optional<T> pop(Deadline deadline){
		std::unique_lock lock(mutex_);
		not_empty_.wait_until(lock, deadline, [&] { return closed_ || !values_.empty(); });
		std::optional<T> out;
		if (!values_.empty()){
			out = std::move(values_.front());
			values_.pop_front();
		}
		lock.unlock();
		not_full_.notify_one();
		return out;
	}

	// closed and empty: the consumer can stop
	[[nodiscard]] bool drained() const{
		const std::scoped_lock lock(mutex_);
		return closed_ && values_.empty();
	}

	void close(){
		{
			const std::scoped_lock lock(mutex_);
			closed_ = true;
		}
		not_full_.notify_all();
		not_empty_.notify_all();
	}

private:
	mutable std::mutex mutex_;
	std::condition_variable not_full_;
	std::condition_variable not_empty_;
	size_t capacity_;
	std::deque<T> values_;
	bool closed_ = false;
};

}  // namespace gfs
