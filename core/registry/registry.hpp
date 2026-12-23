// the registry builds the implementations a GuildConfig names (Architecture §3); the only code in
// core/ that names concrete classes of several modules. With a root key each member holds its own
// key and chain in an identity file. Without one every key derives from the seed and the name, so
// whoever holds such a guild.toml can derive every key, the root's included.
#pragma once

#include <memory>
#include <string>

#include "engine/api.hpp"
#include "engine/roles.hpp"
#include "guild/guild.hpp"
#include "identity/delegation_chain/identity_file.hpp"

namespace gfs{

// the registry of one role over `file` (engine/roles.hpp), as open_client, start_peer and tests use it
[[nodiscard]] std::unique_ptr<IRegistry> make_registry(const GuildFile &file);

// the roles, each built with a registry of its own over `file`: what app/ opens a client and starts
// a peer with
[[nodiscard]] Result<Client> open_client(const GuildFile &file, const Machine &machine);
[[nodiscard]] Result<std::unique_ptr<RunningPeer>> start_peer(const GuildFile &file, const Machine &machine);

// guildfs init: writes a new guild root to the identity file `file` and returns its public key
[[nodiscard]] Result<PeerId> init_root(const std::string &file);
// guildfs invite: writes to `file` the identity of a member of `role` (peer, keeper, relay, user or
// approver), issued by the root in `root_file`, and returns its public key. An existing file keeps
// its key and gets a fresh chain.
[[nodiscard]] Result<PeerId> invite_member(const std::string &root_file, const std::string &file,
                                           const std::string &role);

}  // namespace gfs
