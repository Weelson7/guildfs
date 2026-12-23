#include "discovery/static_address_book/static_address_book.hpp"

#include <algorithm>

namespace gfs{

StaticAddressBook::StaticAddressBook(const std::map<PeerId, std::vector<PeerAddress>> &book){
	for (const auto &entry : book){
		std::ranges::for_each(entry.second, [&](const PeerAddress &a) { learn(entry.first, a); });
	}
}

std::vector<PeerAddress> StaticAddressBook::addresses(const PeerId &peer) const{
	const std::scoped_lock lock(mutex_);
	const auto it = book_.find(peer);
	return it == book_.end() ? std::vector<PeerAddress>{} : it->second;
}

// inserted after every address of the same or a better path kind, so each kind keeps the order it
// was learned in
void StaticAddressBook::learn(const PeerId &peer, const PeerAddress &address){
	const std::scoped_lock lock(mutex_);
	std::vector<PeerAddress> &list = book_[peer];
	if (std::ranges::find(list, address) == list.end()){
		list.insert(std::ranges::find_if(list, [&](const PeerAddress &a) { return a.kind > address.kind; }),
		            address);
	}
}

}  // namespace gfs
