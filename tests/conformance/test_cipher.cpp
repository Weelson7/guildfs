// ICipher conformance (Architecture §3, §5.4): every implementation is listed in implementations()
// and must pass every case unmodified
#include <doctest/doctest.h>

#include <functional>
#include <map>
#include <memory>
#include <string_view>
#include <thread>
#include <vector>

#include "cipher/aead/aead.hpp"
#include "cipher/api.hpp"
#include "cipher/plain/plain.hpp"
#include "support/fixtures.hpp"

namespace{

struct Implementation{
	std::string_view name;
	std::function<std::unique_ptr<gfs::ICipher>()> make;
};

std::vector<Implementation> implementations(){
	const auto sealing = [](gfs::Aead pieces){
		return [pieces]{
			gfs::Secret secret{};
			secret[0] = 7;
			return std::make_unique<gfs::AeadCipher>(
				pieces, std::map<gfs::LayerId, gfs::Secret>{{gfs::LayerId{0}, secret}});
		};
	};
	return {{"plain", [] { return std::make_unique<gfs::PlainCipher>(); }},
	        {"xchacha", sealing(gfs::Aead::xchacha)},
	        {"aegis", sealing(gfs::Aead::aegis)}};
}

constexpr gfs::LayerId LAYER{0};

}  // namespace

TEST_CASE("cipher conformance: open restores exactly what seal was given, piece by piece"){
	for (const Implementation &impl : implementations()){
		CAPTURE(impl.name);
		const auto cipher = impl.make();
		const uint64_t most = gfs::PIECE_SIZE - cipher->overhead();
		for (const uint64_t size : {uint64_t{0}, uint64_t{1}, uint64_t{1000}, most}){
			const gfs::Bytes data = gfs::test::pattern(size);
			const auto key = cipher->key_for(LAYER, data, 0);
			REQUIRE(key.ok());
			CHECK(cipher->unwrap(LAYER, key.value().wrapped).value() == key.value().key);
			const auto sealed = cipher->seal(key.value().key, 3, data);
			REQUIRE(sealed.ok());
			CHECK(sealed.value().size() == size + cipher->overhead());
			CHECK(sealed.value().size() <= gfs::PIECE_SIZE);
			CHECK(cipher->open(key.value().key, 3, sealed.value()).value() == data);
		}
	}
}

TEST_CASE("cipher conformance: pieces sealed on several threads at once seal as one by one"){
	for (const Implementation &impl : implementations()){
		CAPTURE(impl.name);
		const auto cipher = impl.make();
		const gfs::Bytes data = gfs::test::pattern(gfs::PIECE_SIZE - cipher->overhead(), 5);
		const gfs::Bytes key = cipher->key_for(LAYER, data, 0).value().key;
		std::vector<gfs::Bytes> together(8);
		std::vector<std::thread> threads;
		for (uint32_t i = 0; i < together.size(); ++i){
			threads.emplace_back([&, i] { together[i] = cipher->seal(key, i, data).value(); });
		}
		for (std::thread &t : threads){
			t.join();
		}
		for (uint32_t i = 0; i < together.size(); ++i){
			CHECK(together[i] == cipher->seal(key, i, data).value());
			CHECK(cipher->open(key, i, together[i]).value() == data);
		}
	}
}

TEST_CASE("cipher conformance: the same plaintext gets the same key, another one a different check"){
	for (const Implementation &impl : implementations()){
		CAPTURE(impl.name);
		const auto cipher = impl.make();
		const auto a = cipher->key_for(LAYER, gfs::test::pattern(100), 0);
		const auto again = cipher->key_for(LAYER, gfs::test::pattern(100), 0);
		const auto b = cipher->key_for(LAYER, gfs::test::pattern(100, 1), 0);
		REQUIRE((a.ok() && again.ok() && b.ok()));
		CHECK(a.value().key == again.value().key);
		CHECK(a.value().check == again.value().check);
		CHECK(a.value().check != b.value().check);
	}
}

TEST_CASE("cipher conformance: a segment's key and check cover every one of its pieces"){
	for (const Implementation &impl : implementations()){
		CAPTURE(impl.name);
		const auto cipher = impl.make();
		const gfs::Bytes data = gfs::test::pattern(3 * gfs::PIECE_SIZE + 7);
		gfs::Bytes last = data;
		last.back() ^= std::byte{1};
		const auto a = cipher->key_for(LAYER, data, 0);
		const auto again = cipher->key_for(LAYER, data, 0);
		const auto b = cipher->key_for(LAYER, last, 0);
		REQUIRE((a.ok() && again.ok() && b.ok()));
		CHECK(a.value().key == again.value().key);
		CHECK(a.value().check == again.value().check);
		CHECK(a.value().check != b.value().check);
	}
}

TEST_CASE("cipher conformance: a wrapped key it did not make is refused"){
	for (const Implementation &impl : implementations()){
		CAPTURE(impl.name);
		const auto cipher = impl.make();
		CHECK_FALSE(cipher->unwrap(LAYER, gfs::test::pattern(7)).ok());
	}
}

TEST_CASE("cipher conformance: never opens more than a piece"){
	for (const Implementation &impl : implementations()){
		CAPTURE(impl.name);
		const auto cipher = impl.make();
		const auto key = cipher->key_for(LAYER, gfs::test::pattern(1), 0);
		REQUIRE(key.ok());
		CHECK_FALSE(cipher->open(key.value().key, 0, gfs::test::pattern(gfs::PIECE_SIZE + 1)).ok());
	}
}
