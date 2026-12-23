// whole files in memory, as the tests write and read them; the engine itself only streams
// (put_file's source, get_file's sink, Client::put_from and Client::read)
#pragma once

#include <string>
#include <utility>

#include "engine/api.hpp"
#include "engine/roles.hpp"

namespace gfs::test{

// a source over bytes the caller already holds, which must outlive the put
inline FileSource bytes_source(ByteView data){
	return [data](uint64_t offset, std::span<std::byte> into) -> Result<void>{
		std::ranges::copy(data.subspan(offset, into.size()), into.begin());
		return {};
	};
}

using gfs::get_file;

// the range in memory
inline Result<Bytes> get_file(const FileServices &s, const FileGet &get){
	Bytes out;
	const Result<FileRead> m = gfs::get_file(s, get, [&out](ByteView segment){
		out.insert(out.end(), segment.begin(), segment.end());
		return Result<void>{};
	});
	return m.ok() ? Result<Bytes>(std::move(out)) : Result<Bytes>(m.error());
}

// a Client that also takes and gives whole files
struct Whole : Client{
	// NOLINTNEXTLINE(google-explicit-constructor, hicpp-explicit-conversions): a Client is one
	Whole(Client &&c) : Client(std::move(c)) {}

	Result<uint64_t> put(ByteView data, const std::string &path, const std::string &storage_class){
		return put_from(storage_class, path, data.size(), bytes_source(data));
	}
	Result<Bytes> get(const std::string &path, uint64_t offset = 0, uint64_t size = UINT64_MAX){
		Bytes out;
		const FileGet what{.layer = CLIENT_LAYER, .path = path, .offset = offset, .size = size, .version = 0};
		const Result<Download> got = read(what, [&out](ByteView segment){
			out.insert(out.end(), segment.begin(), segment.end());
			return Result<void>{};
		});
		return got.ok() ? Result<Bytes>(std::move(out)) : Result<Bytes>(got.error());
	}
};

}  // namespace gfs::test
