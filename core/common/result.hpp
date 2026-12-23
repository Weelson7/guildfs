// Result<T>: the single error channel of core, which is built without exceptions
// holds exactly one of a T or an Error, reading the absent side aborts via GFS_ASSERT
#pragma once

#include <initializer_list>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>

#include "common/assert.hpp"

namespace gfs{

struct Error{
	std::string message;
};

template <typename T>
class [[nodiscard]] Result{
	static_assert(!std::is_same_v<T, Error>, "Result<Error> is ambiguous");

public:
	// implicit, so `return value;` and `return Error{...};` both work
	Result(T value) : state_(std::move(value)) {}      // NOLINT(google-explicit-constructor)
	Result(Error error) : state_(std::move(error)) {}  // NOLINT(google-explicit-constructor)

	[[nodiscard]] bool ok() const { return std::holds_alternative<T>(state_); }

	[[nodiscard]] T &value() &{
		GFS_ASSERT(ok(), "value() of a failed Result");
		return *std::get_if<T>(&state_);
	}
	[[nodiscard]] const T &value() const &{
		GFS_ASSERT(ok(), "value() of a failed Result");
		return *std::get_if<T>(&state_);
	}
	[[nodiscard]] T value() &&{
		GFS_ASSERT(ok(), "value() of a failed Result");
		return std::move(*std::get_if<T>(&state_));
	}
	[[nodiscard]] const Error &error() const{
		GFS_ASSERT(!ok(), "error() of a successful Result");
		return *std::get_if<Error>(&state_);
	}

private:
	std::variant<T, Error> state_;
};

template <>
class [[nodiscard]] Result<void>{
public:
	Result() = default;
	Result(Error error) : state_(std::move(error)) {}  // NOLINT(google-explicit-constructor)

	[[nodiscard]] bool ok() const { return std::holds_alternative<std::monostate>(state_); }

	[[nodiscard]] const Error &error() const{
		GFS_ASSERT(!ok(), "error() of a successful Result");
		return *std::get_if<Error>(&state_);
	}

private:
	std::variant<std::monostate, Error> state_;
};

// first of `results` that failed, or null
template <typename... Rs>
[[nodiscard]] const Error *first_error(const Rs &...results){
	for (const Error *e : {(results.ok() ? nullptr : &results.error())...}){
		if (e != nullptr){
			return e;
		}
	}
	return nullptr;
}

}  // namespace gfs

// returns the error of `result` from the calling function if it failed
// a macro, because no function can return from its caller
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage)
#define GFS_TRY(result)                                      \
	if (const auto &gfs_tried = (result); !gfs_tried.ok()) { \
		return gfs_tried.error();                            \
	}                                                        \
	static_cast<void>(0)
