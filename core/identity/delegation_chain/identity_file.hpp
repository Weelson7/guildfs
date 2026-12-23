// a member's identity file and the invitations that issue it (Architecture §6)
// with a root key, each member keeps its key and chain in an identity file (`guildfs init`, `invite`)
// without one, keys derive from the seed and names, and the root issues chains at run time
// files are read and written through file/api.hpp
#pragma once

#include <cstdint>
#include <filesystem>
#include <string_view>

#include "common/crypto.hpp"
#include "common/result.hpp"
#include "identity/api.hpp"
#include "identity/delegation_chain/revocations.hpp"

namespace gfs{

// written readable by its owner only, loading checks the format and that the chain is for the key
[[nodiscard]] Result<void> save_identity(const std::filesystem::path &file, const Identity &id);
[[nodiscard]] Result<Identity> load_identity(const std::filesystem::path &file);
// a new guild root: a fresh key, its self-signed certificate valid from `now_us`, a fresh layer secret
[[nodiscard]] Identity new_root(uint64_t now_us);
// a founder's chain in the guild of `root`: its own certificate, issued afresh so it never expires
[[nodiscard]] Bytes root_chain(const KeyPair &founder, const PeerId &root, uint64_t now_us);
// the identity `inviter` issues a new `role` holding `key`: a chain valid for CERTIFICATE_LIFETIME
// to the inviter's founder, and the layer secret for a reader. An inviter gives no more than it
// holds (Architecture 0.1). Keeper and approver are votes: only a founder makes one, and the guild
// file must name it. A founder makes a founder, which counts once a sealed charter names it.
[[nodiscard]] Result<Identity> invite(const Identity &inviter, std::string_view role, const KeyPair &key,
                                      uint64_t now_us);
// a fresh key, from the OS's randomness
[[nodiscard]] KeyPair new_key();

// the chain the root issues a member at run time in a seed guild: its certificate granting
// `capabilities` in CLIENT_LAYER for CERTIFICATE_LIFETIME, then the root's own
[[nodiscard]] Bytes member_chain(const KeyPair &root, const PeerId &member, uint16_t capabilities,
                                 uint64_t now_us);

// serial of the certificate `root` issues `subject`: from its key and never 0, so revoking one
// member (Architecture §6.3) leaves the others alone; the root's own has serial 0
[[nodiscard]] uint64_t serial_of(const PeerId &root, const PeerId &subject);
// revocation of the certificate `root` issues `subject`, signed by `root`
[[nodiscard]] Revocation revocation_of(const KeyPair &root, const PeerId &subject, uint64_t since_us);

}  // namespace gfs
