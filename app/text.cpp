#include "text.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <utility>

namespace gfs{

namespace{

std::string_view trim(std::string_view s){
	const size_t first = s.find_first_not_of(" \t\r");
	return first == std::string_view::npos ? std::string_view{}
	                                       : s.substr(first, s.find_last_not_of(" \t\r") - first + 1);
}

bool bare_key(std::string_view key){
	return !key.empty() && std::ranges::all_of(key, [](char c){
		return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_' || c == '-';
	});
}

// a basic string starting at text[0] == '"'; `end` receives the index after the closing quote
Result<std::string> string_value(std::string_view text, size_t &end){
	std::string out;
	for (size_t i = 1; i < text.size(); ++i){
		const char c = text[i];
		if (c == '"'){
			end = i + 1;
			return out;
		}
		if (c == '\\' && i + 1 < text.size()){
			const size_t k = std::string_view("\"\\nt").find(text[++i]);
			if (k == std::string_view::npos){
				return Error{std::string("unknown escape \\") + text[i]};
			}
			out += std::string_view("\"\\\n\t")[k];
		} else{
			out += c;
		}
	}
	return Error{"unterminated string"};
}

// the TOML value after '=', with nothing but a comment after it
Result<TextValue> value(std::string_view text){
	size_t end = 0;
	TextValue v;
	if (!text.empty() && text[0] == '"'){
		Result<std::string> s = string_value(text, end);
		GFS_TRY(s);
		v = {.text = std::move(s).value(), .kind = Kind::string, .line = 0};
	} else{
		end = std::min(text.find('#'), text.size());
		const std::string_view word = trim(text.substr(0, end));
		int64_t n = 0;
		const auto [ptr, ec] = std::from_chars(word.data(), word.data() + word.size(), n);
		const bool boolean = word == "true" || word == "false";
		if (!boolean && (ec != std::errc{} || ptr != word.data() + word.size())){
			return Error{"unsupported value '" + std::string(word) + "'"};
		}
		v = {.text = std::string(word), .kind = boolean ? Kind::boolean : Kind::integer, .line = 0};
	}
	const std::string_view rest = trim(text.substr(end));
	return rest.empty() || rest[0] == '#'
	           ? Result<TextValue>(std::move(v))
	           : Result<TextValue>(Error{"unexpected '" + std::string(rest) + "' after the value"});
}

struct Parser{
	explicit Parser(bool is_ini) : ini(is_ini), current(ini ? nullptr : &doc.tables[""]) {}

	bool ini;
	TextDocument doc;
	TextTable *current;  // where keys go; none before an INI file's first section

	// table names are bare keys, so a '#' after the header starts a comment; an INI "[[name]]" is a
	// table named "[name]", no bare key, since INI has no arrays of tables
	Result<void> header(std::string_view text, size_t number){
		const std::string_view line = trim(text.substr(0, text.find('#')));
		const bool array = !ini && line.starts_with("[[");
		const std::string_view close = array ? "]]" : "]";
		if (!line.ends_with(close)){
			return Error{"unterminated table header"};
		}
		const std::string name(trim(line.substr(close.size(), line.size() - 2 * close.size())));
		if (!bare_key(name)){
			return Error{"bad table name '" + name + "'"};
		}
		if (array ? doc.tables.contains(name) : doc.arrays.contains(name)){
			return Error{"[" + name + "] is both a table and an array of tables"};
		}
		if (!array && doc.tables.contains(name)){
			return Error{"table [" + name + "] defined twice"};
		}
		current = array ? &doc.arrays[name].emplace_back() : &doc.tables[name];
		current->line = number;
		return {};
	}

	Result<void> pair(std::string_view line, size_t number) const{
		const size_t eq = line.find('=');
		const std::string key(trim(line.substr(0, eq)));
		if (eq == std::string_view::npos || !bare_key(key) || current == nullptr){
			return Error{current == nullptr ? "expected a [section] before any key" : "expected key = value"};
		}
		if (current->keys.contains(key)){
			return Error{"key '" + key + "' defined twice"};
		}
		const std::string_view after = trim(line.substr(eq + 1));
		Result<TextValue> v =
			ini ? TextValue{.text = std::string(after), .kind = Kind::bare, .line = 0} : value(after);
		GFS_TRY(v);
		v.value().line = number;
		current->keys.emplace(key, std::move(v).value());
		return {};
	}
};

Result<TextDocument> parse(std::string_view text, const std::string &name, bool ini){
	constexpr std::string_view BOM = "\xEF\xBB\xBF";
	text.remove_prefix(text.starts_with(BOM) ? BOM.size() : 0);
	Parser p(ini);
	size_t number = 0;
	for (size_t start = 0; start <= text.size();){
		const size_t stop = std::min(text.find('\n', start), text.size());
		const std::string_view line = trim(text.substr(start, stop - start));
		start = stop + 1;
		++number;
		if (line.empty() || line[0] == '#' || (ini && line[0] == ';')){
			continue;
		}
		const Result<void> parsed = line[0] == '[' ? p.header(line, number) : p.pair(line, number);
		if (!parsed.ok()){
			return Error{name + " line " + std::to_string(number) + ": " + parsed.error().message};
		}
	}
	return std::move(p.doc);
}

}  // namespace

Result<TextDocument> parse_toml(std::string_view text, const std::string &name){
	return parse(text, name, false);
}

Result<TextDocument> parse_ini(std::string_view text, const std::string &name){
	return parse(text, name, true);
}

Fields::Fields(const TextTable &table, std::string where) : table_(&table), where_(std::move(where)) {}

const TextValue *Fields::take(const std::string &key, Kind kind){
	seen_.insert(key);
	const auto it = table_->keys.find(key);
	if (it == table_->keys.end()){
		return nullptr;
	}
	if (it->second.kind != kind && it->second.kind != Kind::bare){
		fail(it->second, key + " has the wrong type");
		return nullptr;
	}
	return &it->second;
}

void Fields::fail(const TextValue &value, const std::string &message){
	if (error_.empty()){
		error_ = "line " + std::to_string(value.line) + ": " + where_ + " " + message;
	}
}

void Fields::text(const std::string &key, std::string &out){
	if (const TextValue *v = take(key, Kind::string)){
		out = v->text;
	}
}

void Fields::flag(const std::string &key, bool &out){
	if (const TextValue *v = take(key, Kind::boolean)){
		out = v->text == "true";
	}
}

std::optional<uint64_t> Fields::whole(const std::string &key, uint64_t low, uint64_t high){
	const TextValue *v = take(key, Kind::integer);
	if (v == nullptr){
		return std::nullopt;
	}
	int64_t n = -1;
	const char *end = v->text.data() + v->text.size();
	const auto [ptr, ec] = std::from_chars(v->text.data(), end, n);
	const auto u = static_cast<uint64_t>(n);
	if (ec != std::errc{} || ptr != end || n < 0 || u < low || u > high){
		fail(*v, key + " = " + v->text + " is not a whole number from " + std::to_string(low) + " to " +
		             std::to_string(high));
		return std::nullopt;
	}
	return u;
}

Result<void> Fields::finish() const{
	if (!error_.empty()){
		return Error{error_};
	}
	for (const auto &[key, value] : table_->keys){
		if (!seen_.contains(key)){
			return Error{"line " + std::to_string(value.line) + ": " + where_ + " unknown key '" + key + "'"};
		}
	}
	return {};
}

}  // namespace gfs
