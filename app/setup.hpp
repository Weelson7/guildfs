// guildfs.ini: this machine's whole setup, apart from the guild file all members share (config.hpp),
// read into guild/guild.hpp's types; the reference guildfs.ini at the repository's root lists every
// section and key with its default
// every key is optional and a missing file is all defaults; unknown keys, bad values and combinations
// that cannot run (invalid, guild/guild.hpp) are errors naming the file, section, key and line
#pragma once

#include <filesystem>
#include <string>
#include <string_view>

#include "common/result.hpp"
#include "guild/guild.hpp"

namespace gfs{

struct Setup{
	GuildConfig config;  // [modules] and the settings
	Machine machine;
};

// `name` names the file in errors
[[nodiscard]] Result<Setup> parse_setup(std::string_view text, const std::string &name = "guildfs.ini");
[[nodiscard]] Result<Setup> load_setup(const std::filesystem::path &path);

}  // namespace gfs
