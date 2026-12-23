// a fresh directory, removed with everything in it when the test ends, permissions restored first
// it lives under $GFS_SCRATCH if set, else on the RAM-backed /dev/shm, else in the system's
// temporary directory (%TEMP% on Windows): the tests write hundreds of MB, which must never put
// the machine's disk (a WSL disk image, say) at risk
// directories a crashed test process left behind are removed by the next process
#pragma once

#include <atomic>
#include <charconv>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

#include "support/os.hpp"

namespace gfs::test{

class ScratchDir{
public:
	ScratchDir(){
		static std::atomic<int> counter{0};
		static const bool swept = (sweep(), true);
		(void)swept;
		path_ = root() / ("guildfs-test-" + std::to_string(process_id()) + "-" + std::to_string(counter++));
		std::filesystem::remove_all(path_);
		std::filesystem::create_directories(path_);
	}
	ScratchDir(const ScratchDir &) = delete;
	ScratchDir &operator=(const ScratchDir &) = delete;
	ScratchDir(ScratchDir &&) = delete;
	ScratchDir &operator=(ScratchDir &&) = delete;
	~ScratchDir() { remove(path_); }

	[[nodiscard]] const std::filesystem::path &path() const { return path_; }

	// removes guildfs-<kind>-<pid>-* directories (tests, the CLI test) whose process is gone
	static void sweep(){
		const std::string prefix = "guildfs-";
		std::vector<std::filesystem::path> stale;
		std::error_code ec;
		for (auto it = std::filesystem::directory_iterator(root(), ec); !ec && it != std::filesystem::end(it);
		     it.increment(ec)){
			const std::string name = it->path().filename().string();
			const size_t kind_end =
				name.starts_with(prefix) ? name.find('-', prefix.size()) : std::string::npos;
			uint64_t pid = 0;
			if (kind_end != std::string::npos &&
			    std::from_chars(name.data() + kind_end + 1, name.data() + name.size(), pid).ec !=
			        std::errc{}){
				pid = 0;
			}
			if (pid > 0 && pid != process_id() && process_gone(pid)){
				stale.push_back(it->path());
			}
		}
		for (const auto &dir : stale){
			remove(dir);
		}
	}

	// makes everything writable again first, so a test that removed permissions cannot block it
	static void remove(const std::filesystem::path &dir){
		std::error_code ec;
		for (auto it = std::filesystem::recursive_directory_iterator(dir, ec);
		     !ec && it != std::filesystem::end(it); it.increment(ec)){
			std::filesystem::permissions(it->path(), std::filesystem::perms::owner_all, ec);
		}
		std::filesystem::remove_all(dir, ec);
	}

	[[nodiscard]] static std::filesystem::path root(){
		// nothing in the tests sets the environment, so reading it from several threads is safe
		const char *chosen = std::getenv("GFS_SCRATCH");  // NOLINT(concurrency-mt-unsafe)
		if (chosen != nullptr && *chosen != '\0'){
			return chosen;
		}
		std::error_code ec;
		if (std::filesystem::is_directory("/dev/shm", ec)){
			return "/dev/shm";
		}
		return std::filesystem::temp_directory_path();
	}

private:
	std::filesystem::path path_;
};

}  // namespace gfs::test
