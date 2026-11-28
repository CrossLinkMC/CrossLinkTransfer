#pragma once

#include "Handoff.hpp"

#include <crosslink/CrossLink.hpp>

#include <memory>

namespace crosslink_transfer {

class TransferConfig;

/// Caches the client's login material on its way to the backend, so a second
/// backend can be logged in with exactly what the first one saw.
class LoginCaptureInterceptor final : public crosslink::net::PacketInterceptor {
public:
    explicit LoginCaptureInterceptor(TransferConfig const& config);
    [[nodiscard]] crosslink::net::Verdict onPacket(crosslink::net::PacketContext& context) override;
    [[nodiscard]] std::string_view name() const noexcept override { return "login-capture"; }

private:
    TransferConfig const& mConfig;
};

/// Keeps runtime-id translation consistent with the last delivered StartGame.
class RuntimeIdInterceptor final : public crosslink::net::PacketInterceptor {
public:
    [[nodiscard]] crosslink::net::Verdict onPacket(crosslink::net::PacketContext& context) override;
    [[nodiscard]] std::string_view name() const noexcept override { return "runtime-id"; }
};

/// Drives a handoff: replays the login on the prewarming leg, answers resource
/// packs on the client's behalf, captures the target's StartGame, walks the client
/// through a dimension load, and swallows anything that would break the illusion.
class HandoffInterceptor final : public crosslink::net::PacketInterceptor {
public:
    explicit HandoffInterceptor(HandoffCoordinator& coordinator, TransferConfig const& config);
    [[nodiscard]] crosslink::net::Verdict onPacket(crosslink::net::PacketContext& context) override;
    [[nodiscard]] std::string_view name() const noexcept override { return "handoff"; }

private:
    HandoffCoordinator&   mCoordinator;
    TransferConfig const& mConfig;
};

} // namespace crosslink_transfer
