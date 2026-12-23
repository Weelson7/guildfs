// guildfsd: this machine's backend (app/backend.hpp) and the commands that make keys, thin by rule;
// prints one JSON value on stdout, {"error": message} with status 1, or 2 for a usage error
//   guildfsd [--setup FILE] [--guild FILE] [--state DIR] [--as USER] [--identity FILE] [--data DIR]
//            serve [peer] | init <file> | seal <guild.toml> --by <founder-file>
//   guildfsd invite <file> --by <inviter-file> --role member|user|peer|relay|keeper|approver|founder
#include <csignal>
#include <cstdio>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "backend.hpp"

namespace{

// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables): set by the signal handler
volatile std::sig_atomic_t signalled = 0;

extern "C" void on_signal(int /*signal*/) { signalled = 1; }

constexpr unsigned char FIRST_PRINTABLE = 0x20;  // control characters print as spaces

// prints {"key": "value"} on a line of its own; a seal's line ends stay line ends
int print(const std::string &key, const std::string &value){
	std::string out = "{\"" + key + "\": \"";
	for (const char c : value){
		if (c == '\n'){
			out += "\\n";
			continue;
		}
		if (c == '"' || c == '\\'){
			out += '\\';
		}
		out += static_cast<unsigned char>(c) < FIRST_PRINTABLE ? ' ' : c;
	}
	std::puts((out + "\"}").c_str());
	(void)std::fflush(stdout);
	return 0;
}

int fail(const std::string &message, int status = 1){
	print("error", message);
	return status;
}

constexpr int USAGE_ERROR = 2;  // as the guildfs command

// runs the backend until SIGINT, SIGTERM or a client's stop; the options replace guildfs.ini's
// [machine], --identity being the peer's identity file when it runs a peer, else the client's
int serve(const gfs::GuildFile &file, const gfs::Machine &machine){
	(void)std::signal(SIGINT, on_signal);
	(void)std::signal(SIGTERM, on_signal);
	const gfs::Result<void> ran = gfs::run_backend(file, machine, [] { return signalled != 0; });
	return ran.ok() ? print("stopped", machine.state) : fail(ran.error().message);
}

int keys(const std::vector<std::string> &args, std::map<std::string, std::string> &options){
	if (args[0] == "init"){
		const auto root = gfs::init_root(args[1]);
		return root.ok() ? print("root", gfs::hex_of(root.value())) : fail(root.error().message);
	}
	if (args[0] == "seal"){
		const auto block = gfs::seal_charter(args[1], options["--by"]);
		return block.ok() ? print("seal", block.value()) : fail(block.error().message);
	}
	const auto key = gfs::invite_member(options["--by"], args[1], options["--role"]);
	return key.ok() ? print("key", gfs::hex_of(key.value())) : fail(key.error().message);
}

// whether `args` is a command guildfsd knows, with its arguments, options anywhere on the line;
// checked before guildfs.ini is read
bool usable(const std::vector<std::string> &args, std::map<std::string, std::string> &options){
	const std::string command = args.empty() ? "" : args[0];
	const bool invite =
		command == "invite" && args.size() == 2 && !options["--by"].empty() && !options["--role"].empty();
	const bool seal = command == "seal" && args.size() == 2 && !options["--by"].empty();
	return (command == "serve" && args.size() <= 2) || (command == "init" && args.size() == 2) || invite ||
	       seal;
}

}  // namespace

int main(int argc, char **argv){
	std::map<std::string, std::string> options{
		{"--setup", "guildfs.ini"}, {"--guild", ""}, {"--state", ""}, {"--as", ""},
		{"--identity", ""},         {"--data", ""},  {"--by", ""},    {"--role", ""}};
	std::vector<std::string> args;
	bool complete = true;  // every option has its value
	for (int i = 1; i < argc; ++i){
		const std::string arg = argv[i];
		if (options.contains(arg)){
			complete = complete && i + 1 < argc;
			options[arg] = i + 1 < argc ? argv[++i] : "";
		} else if (arg != "--json"){
			args.push_back(arg);
		}
	}
	if (!complete || !usable(args, options)){
		return fail(
			"usage: guildfsd [options] serve [peer] | init FILE | invite FILE --by FILE "
			"--role ROLE | seal GUILD --by FILE",
			USAGE_ERROR);
	}
	if (args[0] != "serve"){
		return keys(args, options);
	}
	auto setup = gfs::load_setup(options["--setup"]);
	if (!setup.ok()){
		return fail(setup.error().message);
	}
	gfs::Machine &m = setup.value().machine;
	m.peer = args.size() == 2 ? args[1] : m.peer;
	for (const auto &[given, field] :
	     {std::pair{options["--guild"], &m.guild},
	      {options["--state"], &m.state},
	      {options["--as"], &m.user},
	      {options["--identity"], m.peer.empty() ? &m.identity : &m.peer_identity},
	      {options["--data"], &m.data}}){
		*field = given.empty() ? *field : given;
	}
	const auto file = gfs::load_guild_file(m.guild, setup.value().config);
	return file.ok() ? serve(file.value(), m) : fail(file.error().message);
}
