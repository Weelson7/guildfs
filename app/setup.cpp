#include "setup.hpp"

#include <algorithm>
#include <array>
#include <fstream>
#include <iterator>
#include <limits>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "text.hpp"

namespace gfs{

namespace{

constexpr std::array<std::string_view, 7> SECTIONS{"machine",  "modules", "identity", "redundancy",
                                                   "deletion", "repair",  "tuning"};

constexpr uint64_t MAX_SECONDS = std::numeric_limits<uint32_t>::max();
// how far ahead a drill's clock may run: ten years, past any retention or certificate
constexpr uint64_t MAX_CLOCK_AHEAD_S = 10ULL * 365 * 86400;
// the most each [tuning] key takes: beyond these a value only wastes threads, sockets or time
constexpr uint64_t MAX_PIECE_THREADS = 64;
constexpr uint64_t MAX_SESSIONS_PER_PEER = 16;
constexpr uint64_t MAX_HEDGE_FACTOR = 100;
constexpr uint64_t MAX_HEDGE_FLOOR_MS = 60'000;
constexpr uint64_t MAX_CALLS_AT_ONCE = 256;
constexpr uint64_t MAX_WRITE_SPARES = 8;

const TextTable NO_KEYS;

// one reader per section, so each refuses the keys it does not know
struct Sections{
	explicit Sections(const TextDocument &doc){
		for (const std::string_view name : SECTIONS){
			const auto it = doc.tables.find(std::string(name));
			read.emplace_back(it == doc.tables.end() ? NO_KEYS : it->second, "[" + std::string(name) + "]");
		}
	}

	[[nodiscard]] Fields &operator[](std::string_view name){
		return read.at(static_cast<size_t>(std::ranges::find(SECTIONS, name) - SECTIONS.begin()));
	}

	std::vector<Fields> read;
};

void read_machine(Fields &f, Machine &m){
	for (auto [key, field] : {std::pair{"guild", &m.guild},
	                          {"peer", &m.peer},
	                          {"peer_identity", &m.peer_identity},
	                          {"data", &m.data},
	                          {"listen_host", &m.listen_host},
	                          {"user", &m.user},
	                          {"identity", &m.identity},
	                          {"state", &m.state}}){
		f.text(key, *field);
	}
	f.number("listen_port", m.listen_port);
}

void read_modules(Fields &f, GuildConfig &c){
	for (const ModuleChoice &module : MODULES){
		const TextValue *v = f.take(std::string(module.name), Kind::string);
		if (v != nullptr && !is_implementation(module, v->text)){
			f.fail(*v, std::string(module.name) + " = " + v->text + " is no implementation of it");
		} else if (v != nullptr){
			c.*module.field = v->text;
		}
	}
}

void read_settings(Sections &s, GuildConfig &c){
	s["identity"].number("seed", c.seed);
	for (size_t i = 0; i < STORAGE_CLASSES; ++i){
		s["redundancy"].number(std::string(STORAGE_CLASS_NAMES[i]) + "_replicas", c.replicas[i], 1,
		                       MAX_REPLICAS);
	}
	s["redundancy"].number("erasure_data", c.erasure_data, 1, MAX_ERASURE_UNITS - 1);
	s["redundancy"].number("erasure_parity", c.erasure_parity, 1, MAX_ERASURE_UNITS - 1);
	s["deletion"].number("critical_approvals", c.critical_approvals, 0, MAX_APPROVALS);
	// a scan every 0 seconds would never rest; a delay of 0 repairs at once, a scrub of 0 each round
	for (auto [key, field, low] : {std::tuple{"scan_seconds", &c.repair_scan, uint64_t{1}},
	                               {"archive_delay_seconds", &c.repair_delay_archive, uint64_t{0}},
	                               {"critical_delay_seconds", &c.repair_delay_critical, uint64_t{0}},
	                               {"scrub_seconds", &c.scrub_interval, uint64_t{0}}}){
		auto seconds = static_cast<uint64_t>(field->count());
		s["repair"].number(key, seconds, low, MAX_SECONDS);
		*field = std::chrono::seconds(seconds);
	}
}

// a heartbeat stays under DEAD_TIMEOUT, or every peer would look dead between two rounds
void read_tuning(Fields &f, Tuning &t){
	const auto dead = static_cast<uint64_t>(DEAD_TIMEOUT.count());
	for (auto [key, field, low, high] :
	     {std::tuple{"relay_upgrade_seconds", &t.relay_upgrade, uint64_t{0}, MAX_SECONDS},
	      {"keeper_down_seconds", &t.keeper_down, uint64_t{0}, MAX_SECONDS},
	      {"heartbeat_seconds", &t.heartbeat, uint64_t{1}, dead - 1}}){
		auto seconds = static_cast<uint64_t>(field->count());
		f.number(key, seconds, low, high);
		*field = std::chrono::seconds(seconds);
	}
	f.number("audit_odds", t.audit_odds);
	f.number("full_scan_every", t.full_scan_every, 1);
	f.number("eta_scale", t.eta_scale, 1);
	f.number("chain_cache_entries", t.chain_cache_entries, 1);
	f.number("piece_threads", t.piece_threads, 1, MAX_PIECE_THREADS);
	f.number("sessions_per_peer", t.sessions_per_peer, 1, MAX_SESSIONS_PER_PEER);
	f.number("hedge_factor", t.hedge_factor, 1, MAX_HEDGE_FACTOR);
	auto floor_ms = static_cast<uint64_t>(t.hedge_floor.count());
	f.number("hedge_floor_ms", floor_ms, 1, MAX_HEDGE_FLOOR_MS);
	t.hedge_floor = std::chrono::milliseconds(floor_ms);
	f.number("parallel_calls", t.parallel_calls, 1, MAX_CALLS_AT_ONCE);
	f.number("write_spares", t.write_spares, 0, MAX_WRITE_SPARES);
}

}  // namespace

Result<Setup> parse_setup(std::string_view text, const std::string &name){
	const Result<TextDocument> doc = parse_ini(text, name);
	GFS_TRY(doc);
	const auto unknown = std::ranges::find_if(doc.value().tables, [](const auto &section){
		return std::ranges::find(SECTIONS, section.first) == SECTIONS.end();
	});
	if (unknown != doc.value().tables.end()){
		return Error{name + " line " + std::to_string(unknown->second.line) + ": unknown section [" +
		             unknown->first + "]"};
	}
	Setup setup;
	Sections sections(doc.value());
	read_machine(sections["machine"], setup.machine);
	// a drill's clock: retentions, certificates and purges see this machine that far ahead
	uint64_t ahead = 0;
	sections["machine"].number("clock_ahead_seconds", ahead, 0, MAX_CLOCK_AHEAD_S);
	if (ahead > 0){
		setup.config.clock = [ahead] { return wall_us() + to_us(std::chrono::seconds(ahead)); };
	}
	read_modules(sections["modules"], setup.config);
	read_settings(sections, setup.config);
	read_tuning(sections["tuning"], setup.config.tuning);
	for (const Fields &f : sections.read){
		const Result<void> done = f.finish();
		if (!done.ok()){
			return Error{name + " " + done.error().message};
		}
	}
	const std::optional<std::string> why = invalid(setup.config);
	return why ? Result<Setup>(Error{name + ": " + *why}) : Result<Setup>(std::move(setup));
}

// a missing file is every default; relative paths are taken from the file's directory
Result<Setup> load_setup(const std::filesystem::path &path){
	std::error_code ec;
	const bool exists = std::filesystem::exists(path, ec);
	std::ifstream in(path, std::ios::binary);
	if (exists && (!in || !std::filesystem::is_regular_file(path, ec))){
		return Error{"cannot read " + path.string() + (in ? ": it is no file" : "")};
	}
	const std::string text = exists ? std::string(std::istreambuf_iterator<char>(in), {}) : "";
	Result<Setup> setup = parse_setup(text, path.string());
	if (!setup.ok()){
		return setup;
	}
	Machine &m = setup.value().machine;
	for (std::string *p : {&m.guild, &m.peer_identity, &m.data, &m.identity, &m.state}){
		if (!p->empty() && std::filesystem::path(*p).is_relative()){
			*p = (path.parent_path() / *p).string();
		}
	}
	return setup;
}

}  // namespace gfs
