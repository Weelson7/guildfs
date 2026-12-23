// what a certificate grants in a layer (Architecture §6): the identity backend checks it, a module
// that checks rights is handed a function that asks it
#pragma once

#include <cstdint>

namespace gfs{

// bit values travel in certificates: append only, never renumber
enum class Capability : uint16_t{
	read = 1U << 0U,
	write = 1U << 1U,
	remove = 1U << 2U,
	store_plaintext = 1U << 3U,
	store_encrypted = 1U << 4U,
	advertise = 1U << 5U,
	approve_critical_delete = 1U << 6U,
	keeper = 1U << 7U,
	admin = 1U << 8U,
	relay = 1U << 9U,
};

}  // namespace gfs
