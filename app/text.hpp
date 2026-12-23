// the two configuration formats, read line by line into one document, and a reader of their keys
// guild.toml: a TOML subset, [table] and [[array]] headers, `key = value` with a basic string, a
// decimal integer or a boolean, `#` comments
// guildfs.ini: plain INI, a value is the rest of the line trimmed, read as its reader asks, '#' or ';'
// start comments, a key needs a section; both UTF-8, BOM optional, else an error naming file and line
#pragma once

#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "common/result.hpp"

namespace gfs{

enum class Kind : uint8_t { string, integer, boolean, bare };  // bare: any INI value

struct TextValue{
	std::string text;  // a string unescaped, anything else as written
	Kind kind = Kind::bare;
	size_t line = 0;
};

struct TextTable{
	size_t line = 0;  // of its header
	std::map<std::string, TextValue> keys;
};

struct TextDocument{
	std::map<std::string, TextTable> tables;               // "" holds keys before any header
	std::map<std::string, std::vector<TextTable>> arrays;  // [[name]] entries, in order
};

// `name` names the file in errors
[[nodiscard]] Result<TextDocument> parse_toml(std::string_view text, const std::string &name = "guild.toml");
[[nodiscard]] Result<TextDocument> parse_ini(std::string_view text, const std::string &name = "guildfs.ini");

// reads one table's keys into their fields, which keep their value when the key is absent; keeps
// the first error, naming the key's line and `where`, the table, and finish() refuses keys nobody read
class Fields{
public:
	Fields(const TextTable &table, std::string where);

	// the value of `key` if it is of `kind` or bare; null if absent or of another kind
	[[nodiscard]] const TextValue *take(const std::string &key, Kind kind);
	void fail(const TextValue &value, const std::string &message);

	void text(const std::string &key, std::string &out);
	void flag(const std::string &key, bool &out);
	// a whole number from `low` to `high`
	[[nodiscard]] std::optional<uint64_t> whole(const std::string &key, uint64_t low, uint64_t high);
	template <typename T>
	void number(const std::string &key, T &out, uint64_t low = 0,
	            uint64_t high = std::numeric_limits<T>::max()){
		if (const std::optional<uint64_t> n = whole(key, low, high)){
			out = static_cast<T>(*n);
		}
	}

	[[nodiscard]] Result<void> finish() const;

private:
	const TextTable *table_;
	std::string where_;
	std::set<std::string> seen_;
	std::string error_;
};

}  // namespace gfs
