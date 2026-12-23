#include "transport/in_process/in_process.hpp"

#include <utility>

namespace gfs{

void InProcessHub::attach(const PeerId &peer, Handler handler){
	handlers_.insert_or_assign(peer, std::move(handler));
}

Result<Bytes> InProcessHub::dispatch(const Credential &from, const Call &call) const{
	const auto it = handlers_.find(call.to);
	if (it == handlers_.end()){
		return Error{"in_process: peer " + short_hex(call.to) + " is unreachable"};
	}
	return it->second(from, call.type, call.payload);
}

InProcessTransport::InProcessTransport(InProcessHub &hub, Credential self)
	: hub_(&hub), self_(std::move(self)) {}

Result<Bytes> InProcessTransport::call(const Call &call) { return hub_->dispatch(self_, call); }

void InProcessTransport::serve(Handler handler) { hub_->attach(self_.subject, std::move(handler)); }

}  // namespace gfs
