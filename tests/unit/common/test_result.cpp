#include <doctest/doctest.h>

#include <memory>
#include <string>

#include "common/result.hpp"

namespace{

gfs::Result<int> positive(int x){
	if (x <= 0){
		return gfs::Error{"not positive: " + std::to_string(x)};
	}
	return x;
}

gfs::Result<void> check_even(int x){
	if (x % 2 != 0){
		return gfs::Error{"odd: " + std::to_string(x)};
	}
	return {};
}

}  // namespace

TEST_CASE("Result holds a value"){
	const auto r = positive(7);
	REQUIRE(r.ok());
	CHECK(r.value() == 7);
}

TEST_CASE("Result holds an error message"){
	const auto r = positive(-2);
	REQUIRE_FALSE(r.ok());
	CHECK(r.error().message == "not positive: -2");
}

TEST_CASE("Result value is mutable through a non-const lvalue"){
	auto r = positive(1);
	r.value() = 5;
	CHECK(r.value() == 5);
}

TEST_CASE("Result moves out a move-only value"){
	gfs::Result<std::unique_ptr<int>> r = std::make_unique<int>(3);
	const auto p = std::move(r).value();
	REQUIRE(p != nullptr);
	CHECK(*p == 3);
}

TEST_CASE("Result<void> reports success and failure"){
	CHECK(check_even(4).ok());
	const auto r = check_even(3);
	REQUIRE_FALSE(r.ok());
	CHECK(r.error().message == "odd: 3");
}

TEST_CASE("result: first_error picks the first failure, in argument order"){
	const gfs::Result<int> fine = 1;
	const gfs::Result<int> first = gfs::Error{"first"};
	const gfs::Result<void> second = gfs::Error{"second"};
	const gfs::Result<void> done;
	CHECK(gfs::first_error(fine) == nullptr);
	CHECK(gfs::first_error(first)->message == "first");
	CHECK(gfs::first_error(fine, first, second)->message == "first");
	CHECK(gfs::first_error(first, fine, done)->message == "first");
	CHECK(gfs::first_error(fine, fine, second)->message == "second");
	CHECK(gfs::first_error(fine, fine, done) == nullptr);
	CHECK(gfs::first_error(second, first)->message == "second");
	CHECK(gfs::first_error(done, first)->message == "first");
	CHECK(gfs::first_error(done, fine) == nullptr);
}
