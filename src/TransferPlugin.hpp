#pragma once

#include "Handoff.hpp"
#include "Interceptors.hpp"
#include "TransferConfig.hpp"

#include <crosslink/CrossLink.hpp>

#include <memory>

namespace crosslink_transfer {

/// Gateway-side half of the seamless transfer.
///
/// Everything this plugin does is expressed through the gateway's public API: it
/// subscribes to events, installs packet interceptors on a session's pipeline, and
/// talks to the backend agents over the control channel. The gateway core itself
/// only forwards packets.
class TransferPlugin {
public:
    static TransferPlugin& getInstance();

    TransferPlugin() : mSelf(*crosslink::plugin::NativePlugin::current()) {}

    [[nodiscard]] crosslink::plugin::Plugin& getSelf() const { return mSelf; }

    bool load();
    bool enable();
    bool disable();
    bool unload();

    [[nodiscard]] TransferConfig const& config() const noexcept { return mConfig; }
    [[nodiscard]] HandoffCoordinator&    coordinator() { return *mCoordinator; }

private:
    void onLoginOutbound(crosslink::LoginOutboundEvent& event);
    void onSessionOpened(crosslink::SessionOpenedEvent& event);
    void onTransferRequest(crosslink::control::AgentChannel& agent, crosslink::control::Json const& payload);

    crosslink::plugin::Plugin&                 mSelf;
    TransferConfig                             mConfig;
    std::unique_ptr<HandoffCoordinator>        mCoordinator;
    std::shared_ptr<LoginCaptureInterceptor>   mLoginCapture;
    std::shared_ptr<RuntimeIdInterceptor>      mRuntimeId;
    std::shared_ptr<HandoffInterceptor>        mHandoffDriver;
};

} // namespace crosslink_transfer
