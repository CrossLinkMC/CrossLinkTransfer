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

    if (id == proto::PacketId::PlayerAuthInput) {
        if (const auto tick = proto::playerAuthInputTick(context.packet())) state->setClientInputTick(*tick);
        return net::Verdict::Forward;
    }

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
    const auto handoff = state->handoff();
    if (handoff && !handoff->finished()) {
        if (context.flow() == net::Flow::ToClient
            && context.server() == handoff->target() && !handoff->startGameDelivered.load()) {
            return net::Verdict::Forward;
        }
        if (context.flow() == net::Flow::ToBackend && handoff->phase() != HandoffPhase::Prewarming
            && !handoff->startGameDelivered.load() && context.id() != proto::PacketId::ServerboundLoadingScreen) {
            return net::Verdict::Drop;
        }
    }
    const auto [clientId, backendId] = state->runtimeIds();
    auto& packet = context.packet();
    if (context.flow() == net::Flow::ToBackend && backendId != 0) {
        if (auto* action = proto::asOrNull<proto::PlayerActionPacket>(packet)) {
            if (!action->decode()) return net::Verdict::Drop;
            const auto original = action->runtimeId();
            if (original == clientId || original == state->initialClientRuntimeId()) {
                action->setRuntimeId(backendId);
                if (!action->encode()) return net::Verdict::Drop;
            }
            if (action->isDimensionChangeAck()) {
                log().debug(
                    "session {}: dimension acknowledgement runtime {} -> {} on '{}'",
                    context.session().id().str(), original, action->runtimeId(), context.server().str()
                );
            }
            return net::Verdict::Forward;
        }
        if (auto* initialized = proto::asOrNull<proto::SetLocalPlayerAsInitializedPacket>(packet)) {
            if (!initialized->decode()) return net::Verdict::Drop;
            if (initialized->runtimeId() == clientId || initialized->runtimeId() == state->initialClientRuntimeId()) {
                initialized->setRuntimeId(backendId);
                if (!initialized->encode()) return net::Verdict::Drop;
            }
            return net::Verdict::Forward;
        }
        if (auto* respawn = proto::asOrNull<proto::RespawnPacket>(packet)) {
            if (!respawn->decode()) return net::Verdict::Drop;
            if (respawn->runtimeId() == clientId || respawn->runtimeId() == state->initialClientRuntimeId()) {
                respawn->setRuntimeId(backendId);
                if (!respawn->encode()) return net::Verdict::Drop;
            }
            return net::Verdict::Forward;
        }
    }
    if (context.flow() == net::Flow::ToBackend && context.id() == proto::PacketId::Interact) {
        if (auto* interact = proto::asOrNull<proto::RuntimeIdPacket>(packet)) {
            const auto inventoryOpen = interact->isInventoryOpen();
            if (!inventoryOpen) return net::Verdict::Drop;
            if (*inventoryOpen && backendId != 0) {
                const auto original = interact->runtimeId();
                if (!original) return net::Verdict::Drop;
                // Opening the player's inventory never targets another actor.
                if (*original != backendId && !interact->setRuntimeId(backendId)) return net::Verdict::Drop;
                log().debug(
                    "session {}: inventory open target {} -> {} on '{}'",
                    context.session().id().str(), *original, backendId, context.server().str()
                );
                return net::Verdict::Forward;
            }
        }
    }
    if (context.flow() == net::Flow::ToBackend && backendId != 0 && clientId == backendId
        && (context.id() == proto::PacketId::Animate || context.id() == proto::PacketId::MobEquipment
            || context.id() == proto::PacketId::MovePlayer)) {
        if (auto* runtime = proto::asOrNull<proto::RuntimeIdPacket>(packet)) {
            const auto id = runtime->runtimeId();
            if (id && *id == state->initialClientRuntimeId() && *id != backendId
                && !runtime->setRuntimeId(backendId)) return net::Verdict::Drop;
        }
    }
    if (clientId == 0 || backendId == 0 || clientId == backendId) return net::Verdict::Forward;

    const auto from = context.flow() == net::Flow::ToClient ? backendId : clientId;
    const auto to = context.flow() == net::Flow::ToClient ? clientId : backendId;

    if (auto* runtimeIdPacket = proto::asOrNull<proto::RuntimeIdPacket>(packet)) {
        if (const auto current = runtimeIdPacket->runtimeId(); current && *current == from) {
            runtimeIdPacket->setRuntimeId(to);
        }
        return net::Verdict::Forward;
    }
    if (auto* action = proto::asOrNull<proto::PlayerActionPacket>(packet)) {
        if (auto decoded = action->decode(); decoded && action->runtimeId() == from) {
            action->setRuntimeId(to);
            if (!action->encode()) return net::Verdict::Drop;
        }
        return net::Verdict::Forward;
    }
    if (auto* initialized = proto::asOrNull<proto::SetLocalPlayerAsInitializedPacket>(packet)) {
        if (auto decoded = initialized->decode(); decoded && initialized->runtimeId() == from) {
            initialized->setRuntimeId(to);
            if (!initialized->encode()) return net::Verdict::Drop;
        }
        return net::Verdict::Forward;
    }
    if (auto* respawn = proto::asOrNull<proto::RespawnPacket>(packet)) {
        if (const auto decoded = respawn->decode(); decoded && respawn->runtimeId() == from) {
            respawn->setRuntimeId(to);
            if (!respawn->encode()) return net::Verdict::Drop;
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

    // Detaching saves and releases the player on the source, which makes BDS emit
    // a Disconnect. The client must never see it: its session lives on the gateway,
    // and the source leg is about to be replaced anyway.
    if (handoff && !handoff->finished() && context.flow() == net::Flow::ToClient
        && id == proto::PacketId::Disconnect && context.server() == handoff->source()) {
        log().info(
            "handoff {}: swallowed the source Disconnect, the client stays on the gateway",
            handoff->operationId()
        );
        return net::Verdict::Drop;
    }

    if (context.flow() == net::Flow::ToClient && context.isCurrentBackend()
        && context.server() != session.currentServer()) {
        return net::Verdict::Drop;
    }

    if (context.flow() == net::Flow::ToBackend && id == proto::PacketId::ServerboundLoadingScreen) {
        auto* loading = proto::asOrNull<proto::LoadingScreenPacket>(context.packet());
        if (loading) {
            auto handled = state->handleLoadingScreen(*loading);
            if (!handled) {
                log().warn("session {}: loading-screen handling failed: {}", session.id().str(), handled.error().message);
                return net::Verdict::Drop;
            }
            if (*handled != LoadingScreenResult::Forward) {
                if (handoff && handoff->dimensionBridgeActive.load()) {
                    if (*handled == LoadingScreenResult::Started) {
                        mCoordinator.clientLoadingStarted(handoff);
                    } else if (*handled == LoadingScreenResult::Ended) {
                        mCoordinator.clientLoadingEnded(handoff);
                    }
                }
                return net::Verdict::Consumed;
            }
        }
    }

    if (context.flow() == net::Flow::ToBackend) {
        if (auto* action = proto::asOrNull<proto::PlayerActionPacket>(context.packet())) {
            if (!action->decode()) return net::Verdict::Drop;
            if (action->isDimensionChangeAck() && state->consumeGatewayDimensionAck()) return net::Verdict::Consumed;
        }
        if (auto* request = proto::asOrNull<proto::SubChunkRequestPacket>(context.packet())) {
            if (!request->decode()) return net::Verdict::Drop;
            if (request->dimension() != state->clientDimension()) {
                request->setDimension(state->clientDimension());
                if (!request->encode()) return net::Verdict::Drop;
            }
            return net::Verdict::Forward;
        }
        if (state->gatewayDimensionLoadActive()) return net::Verdict::Drop;
    }

    if (!handoff || handoff->finished()) {
        if (context.flow() != net::Flow::ToClient || !context.isCurrentBackend()) return net::Verdict::Forward;
        if (id == proto::PacketId::NetworkSettings) return net::Verdict::Drop;
        if (id == proto::PacketId::StartGame) {
            if (auto* startGame = proto::asOrNull<proto::StartGamePacket>(context.packet())) {
                if (auto decoded = startGame->decode(); !decoded) {
                    log().warn("cannot decode StartGame: {}", decoded.error().message);
                    return net::Verdict::Drop;
                }
                state->setRuntimeIds(startGame->runtimeId(), startGame->runtimeId());
                state->setClientUniqueId(startGame->actorUniqueId());
                state->setClientDimension(startGame->dimension());
                state->setClientGameType(startGame->effectiveGameType());
                log().debug("session {}: client runtime id {}, dimension {}", session.id().str(), startGame->runtimeId(), startGame->dimension());
            }
        }
        if (auto encoded = context.packet().encode(); !encoded) return net::Verdict::Drop;
        if (auto delivered = state->deliverWorldPacket(crosslink::Bytes{context.packet().bytes()}, id == proto::PacketId::StartGame, context.server()); !delivered) {
            log().warn("session {}: cannot deliver world packet {}: {}", session.id().str(), context.packet().name(), delivered.error().message);
        }
        return net::Verdict::Consumed;
    }

    const auto targetLeg = handoff->targetLeg();
    const bool fromTarget = targetLeg != nullptr && context.server() == handoff->target();

    if (context.flow() == net::Flow::ToBackend) {
        if (!context.isCurrentBackend()) return net::Verdict::Drop;
        return net::Verdict::Forward;
    }

    // ---- traffic from the target, before and during binding ---------------
    if (!fromTarget) return net::Verdict::Forward;

    if (!context.isCurrentBackend()) switch (id) {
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
    case proto::PacketId::NetworkSettings: {
        // The target announced its framing and the gateway already switched this
        // leg's compression, so the replayed login goes out under the new framing.
        // This is the trigger: StartGame only ever follows a login, so waiting for
        // it here would deadlock the prewarm.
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
        auto* login = proto::asOrNull<proto::LoginPacket>(**wrapped);
        if (login == nullptr) {
            mCoordinator.abort(handoff, "the cached login is not a LoginPacket");
            return net::Verdict::Consumed;
        }
        // The typed view is lazy: without decoding, the connection request the
        // re-signer reads is still empty.
        if (auto decoded = login->decode(); !decoded) {
            mCoordinator.abort(handoff, std::format("cannot decode the cached login: {}", decoded.error().message));
            return net::Verdict::Consumed;
        }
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
        handoff->targetUniqueId = startGame->actorUniqueId();
        handoff->targetDimension = startGame->dimension();
        handoff->targetGameType = startGame->effectiveGameType();
        handoff->targetPosition = startGame->position();

        // Capture StartGame at its actual place in the target stream. The binding
        // thread releases it only after the source player has been detached.
        handoff->startGamePacket = context.packet().bytes();
        if (auto queued = handoff->forwardOrQueueTargetPacket(session, crosslink::Bytes{context.packet().bytes()}, true); !queued) {
            mCoordinator.abort(handoff, queued.error().message);
            return net::Verdict::Consumed;
        }
        mCoordinator.targetReady(handoff);
        return net::Verdict::Consumed;
    }
    default:
        break;
    }

    // A second login-success status is not a world packet. Target registries,
    // crafting data and chunks must follow StartGame in their original order.
    if (id == proto::PacketId::PlayStatus) {
        if (auto* status = proto::asOrNull<proto::PlayStatusPacket>(context.packet())) {
            if (auto decoded = status->decode(); decoded && status->isLoginSuccess()) return net::Verdict::Consumed;
        }
    }
    if (auto queued = handoff->forwardOrQueueTargetPacket(session, crosslink::Bytes{context.packet().bytes()}); !queued) {
        mCoordinator.abort(handoff, queued.error().message);
    }
    return net::Verdict::Consumed;
}

} // namespace crosslink_transfer
