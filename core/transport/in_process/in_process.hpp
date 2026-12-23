// InProcessTransport: the baseline ITransport, for peers in one process (tests, the simulator); a
// hub calls the addressed peer's handler directly and trusts each endpoint's credential.
// One thread; every endpoint serves before the first call.
#pragma once

#include <map>

#include "transport/api.hpp"

namespace gfs{

class InProcessHub{
public:
	InProcessHub() = default;
	InProcessHub(const InProcessHub &) = delete;
	InProcessHub &operator=(const InProcessHub &) = delete;
	~InProcessHub() = default;

	void attach(const PeerId &peer, Handler handler);
	[[nodiscard]] Result<Bytes> dispatch(const Credential &from, const Call &call) const;

private:
	std::map<PeerId, Handler> handlers_;
};

class InProcessTransport final : public ITransport{
public:
	InProcessTransport(InProcessHub &hub, Credential self);

	[[nodiscard]] Result<Bytes> call(const Call &call) override;
	void serve(Handler handler) override;

private:
	InProcessHub *hub_;
	Credential self_;
};

}  // namespace gfs
