// the backend: one process per machine, built from its guildfs.ini (setup.hpp), running its peer
// and a Client for its member (Architecture §4)
// clients reach it over the local interface (local.hpp, docs/LocalInterface.md): TCP on 127.0.0.1,
// port in <state>/backend.port, token in <state>/backend.token, one backend per <state>/backend.lock
// a thread per connection, each running its request at once on the one Client they share
#pragma once

#include <cstddef>
#include <functional>

#include "config.hpp"
#include "engine/roles.hpp"

namespace gfs{

inline constexpr size_t MAX_CONNECTIONS = 32;

// starts the backend of `machine` and serves until a client sends stop or `interrupted` returns
// true, checked every ACCEPT_POLL, then shuts it down; an error only if it could not start
[[nodiscard]] Result<void> run_backend(const GuildFile &file, const Machine &machine,
                                       const std::function<bool()> &interrupted);

}  // namespace gfs
