#include "Interceptors.hpp"

#include "TransferSession.hpp"

#include <format>

namespace crosslink_transfer {
namespace {

namespace proto = crosslink::proto;
namespace net = crosslink::net;

crosslink::Logger& log() { return crosslink::LoggerRegistry::instance().getOrCreate("transfer"); }

bool isCachedClientInit(proto::PacketId id) noexcept {
    switch (id) {
    case proto::PacketId::ClientCacheStatus:
    case proto::PacketId::RequestChunkRadius:
    case proto::PacketId::UpdateClientOptions:
    case proto::PacketId::ServerboundPackSettingChange:
        return true;
    default:
        return false;
    }
}

/// Sends a packet to one specific leg, whatever the routing currently says.
void sendToLeg(net::ConnectionPtr const& leg, proto::Packet& packet) {
    if (!leg) return;
    if (auto encoded = packet.encode(); !encoded) {
        log().warn("cannot encode {}: {}", packet.name(), encoded.error().message);
        return;
    }
    if (auto sent = leg->send(crosslink::ByteSpan{packet.bytes()}, false); !sent) {
        log().warn("cannot send {} to '{}': {}", packet.name(), leg->label(), sent.error().message);
    }
}

} // namespace

// ---- LoginCapture -------------------------------------------------------

LoginCaptureInterceptor::LoginCaptureInterceptor(TransferConfig const& config) : mConfig(config) {}

net::Verdict LoginCaptureInterceptor::onPacket(net::PacketContext& context) {
    if (context.flow() != net::Flow::ToBackend) return net::Verdict::Forward;

    auto state = transferSession(context.session());
    const auto id = context.id();

    if (id == proto::PacketId::RequestNetworkSettings) {
        state->cacheNetworkSettingsRequest(context.packet().bytes());
        return net::Verdict::Forward;
    }

    if (!isCachedClientInit(id)) return net::Verdict::Forward;
    state->cacheClientInit(id, context.packet().bytes());

    // A blob cache built against one server must never be replayed by another, so
    // every backend is told the client has none.
    if (id == proto::PacketId::ClientCacheStatus && mConfig.forceDisableClientCache) {
        proto::ClientCacheStatusPacket disabled{false};
        auto& packet = context.packet();
        packet.replaceBytes([&] {
            proto::ClientCacheStatusPacket built{packet.header()};
            built.setCacheSupported(false);
            (void)built.encode();
            return built.bytes();
        }());
        state->cacheClientInit(id, packet.bytes());
    }
    return net::Verdict::Forward;
}

// ---- RuntimeId ----------------------------------------------------------

net::Verdict RuntimeIdInterceptor::onPacket(net::PacketContext& context) {
    auto state = transferSession(context.session());
    const auto clientId = state->clientRuntimeId();
    const auto backendId = state->backendRuntimeId();
    if (clientId == 0 || backendId == 0 || clientId == backendId) return net::Verdict::Forward;

    auto& packet = context.packet();
    const auto from = context.flow() == net::Flow::ToClient ? backendId : clientId;
    const auto to = context.flow() == net::Flow::ToClient ? clientId : backendId;

    if (auto* runtimeIdPacket = proto::asOrNull<proto::RuntimeIdPacket>(packet)) {
        if (const auto current = runtimeIdPacket->runtimeId(); current && *current == from) {
            runtimeIdPacket->setRuntimeId(to);
        }
        return net::Verdict::Forward;
    }
    if (auto* respawn = proto::asOrNull<proto::RespawnPacket>(packet)) {
        if (const auto ignoredRespawn = respawn->decode(); respawn->runtimeId() == from) {
            respawn->setRuntimeId(to);
            (void)respawn->encode();
        }
        return net::Verdict::Forward;
    }
    return net::Verdict::Forward;
}

// ---- Handoff ------------------------------------------------------------

HandoffInterceptor::HandoffInterceptor(HandoffCoordinator& coordinator, TransferConfig const& config)
: mCoordinator(coordinator), mConfig(config) {}

net::Verdict HandoffInterceptor::onPacket(net::PacketContext& context) {
    auto& session = context.session();
    auto state = transferSession(session);
    auto handoff = state->handoff();
    const auto id = context.id();

    // Swallowing a vanilla transfer is not optional: it makes the client dial a new
    // address, which is exactly what this plugin exists to avoid.
    if (mConfig.blockVanillaTransfer && context.flow() == net::Flow::ToClient && id == proto::PacketId::Transfer) {
        log().warn("dropped a TransferPacket from '{}', it would have reconnected the client", context.server().str());
        return net::Verdict::Drop;
    }

    if (!handoff || handoff->finished()) {
        // No handoff running: remember the client's own runtime id and dimension
        // from the world it first loaded.
        if (context.flow() == net::Flow::ToClient && context.isCurrentBackend() && id == proto::PacketId::StartGame) {
            if (auto* startGame = proto::asOrNull<proto::StartGamePacket>(context.packet())) {
                if (const auto ignoredStartGame = startGame->decode(); state->clientRuntimeId() == 0) {
                    state->setClientRuntimeId(startGame->runtimeId());
                    state->setBackendRuntimeId(startGame->runtimeId());
                    state->setClientDimension(startGame->dimension());
                    state->setClientGameType(startGame->effectiveGameType());
                    log().debug(
                        "session {}: client runtime id {}, dimension {}",
                        session.id().str(),
                        startGame->runtimeId(),
                        startGame->dimension()
                    );
                }
            }
        }
        if (context.flow() == net::Flow::ToClient && id == proto::PacketId::ChangeDimension) {
            if (auto* change = proto::asOrNull<proto::ChangeDimensionPacket>(context.packet())) {
                if (const auto ignoredChange = change->decode(); !handoff) state->setClientDimension(change->dimension());
            }
        }
        return net::Verdict::Forward;
    }

    const auto targetLeg = handoff->targetLeg();
    const bool fromTarget = targetLeg != nullptr && context.server() == handoff->target();

    // ---- traffic the client sent while a handoff is running ----------------
    if (context.flow() == net::Flow::ToBackend) {
        if (id == proto::PacketId::ServerboundLoadingScreen) {
            if (auto* loading = proto::asOrNull<proto::LoadingScreenPacket>(context.packet())) {
                if (const auto ignoredLoading = loading->decode(); true) {
                    if (loading->type() == proto::LoadingScreenType::StartLoadingScreen && handoff->dimensionBridgeActive.load()) {
                        mCoordinator.clientLoadingStarted(handoff);
                        return net::Verdict::Forward;
                    }
                    if (loading->type() == proto::LoadingScreenType::EndLoadingScreen && handoff->dimensionBridgeActive.load()) {
                        mCoordinator.clientLoadingEnded(handoff);
                        return net::Verdict::Forward;
                    }
                }
            }
        }
        // Gameplay packets must not reach a backend that is about to release the
        // player, and must not reach the target before it is bound.
        if (!context.isCurrentBackend()) return net::Verdict::Defer;
        return net::Verdict::Forward;
    }

    // ---- traffic from the prewarming target ------------------------------
    if (!fromTarget || context.isCurrentBackend()) return net::Verdict::Forward;

    switch (id) {
    case proto::PacketId::ResourcePacksInfo: {
        proto::ResourcePackClientResponsePacket response{proto::ResourcePackResponse::HaveAllPacks};
        sendToLeg(targetLeg, response);
        return net::Verdict::Consumed;
    }
    case proto::PacketId::ResourcePackStack: {
        proto::ResourcePackClientResponsePacket response{proto::ResourcePackResponse::Completed};
        sendToLeg(targetLeg, response);
        return net::Verdict::Consumed;
    }
    case proto::PacketId::StartGame: {
        auto* startGame = proto::asOrNull<proto::StartGamePacket>(context.packet());
        if (startGame == nullptr) return net::Verdict::Consumed;
        if (auto decoded = startGame->decode(); !decoded) {
            mCoordinator.abort(handoff, std::format("cannot decode the target StartGame: {}", decoded.error().message));
            return net::Verdict::Consumed;
        }

        handoff->targetRuntimeId = startGame->runtimeId();
        handoff->targetDimension = startGame->dimension();
        handoff->targetGameType = startGame->effectiveGameType();
        handoff->targetPosition = startGame->position();

        // Replay the client's login on this leg: the gateway key pair terminates
        // this leg's encryption too, and the identity carriers tell the trusted
        // agent on the target who is arriving.
        const auto loginBytes = state->login();
        if (loginBytes.empty()) {
            mCoordinator.abort(handoff, "no cached login to replay");
            return net::Verdict::Consumed;
        }
        auto wrapped = crosslink::gateway().codecs().wrap(crosslink::Bytes{loginBytes});
        if (!wrapped) {
            mCoordinator.abort(handoff, std::format("cannot reuse the cached login: {}", wrapped.error().message));
            return net::Verdict::Consumed;
        }
        if (auto* login = proto::asOrNull<proto::LoginPacket>(**wrapped)) {
            const auto& identity = session.identity();
            if (auto resigned = login->resign(
                    session.gatewayKeyPair(),
                    identity.xuid.empty() ? std::nullopt : std::optional{mConfig.deviceCarrierPrefix + identity.xuid},
                    identity.xuid.empty() ? std::nullopt : std::optional{mConfig.xuidCarrierPrefix + identity.xuid}
                );
                !resigned) {
                mCoordinator.abort(handoff, std::format("cannot re-sign the login for '{}': {}", handoff->target().str(), resigned.error().message));
                return net::Verdict::Consumed;
            }
            sendToLeg(targetLeg, *login);
        }

        // Keep the StartGame until the client may see the new world; the binding
        // phase rewrites its runtime id and sends it in the right order.
        handoff->startGamePacket = context.packet().bytes();
        mCoordinator.targetReady(handoff);
        return net::Verdict::Consumed;
    }
    default:
        // Everything else from a leg that is not current yet stays invisible.
        return net::Verdict::Consumed;
    }
}

} // namespace crosslink_transfer
