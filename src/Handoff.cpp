#include "Handoff.hpp"

#include "ControlProtocol.hpp"
#include "TransferSession.hpp"

#include <format>

namespace crosslink_transfer {
namespace {

crosslink::Logger& log() { return crosslink::LoggerRegistry::instance().getOrCreate("transfer"); }

bool isTerminal(HandoffPhase phase) noexcept {
    switch (phase) {
    case HandoffPhase::Completed:
    case HandoffPhase::Aborted:
    case HandoffPhase::Failed:
        return true;
    default:
        return false;
    }
}

} // namespace

std::string_view phaseName(HandoffPhase phase) noexcept {
    switch (phase) {
    case HandoffPhase::Idle:                     return "idle";
    case HandoffPhase::Prewarming:               return "prewarming";
    case HandoffPhase::Prepared:                 return "prepared";
    case HandoffPhase::Detached:                 return "detached";
    case HandoffPhase::Binding:                  return "binding";
    case HandoffPhase::WaitingForLoadingScreen:  return "waiting-for-loading-screen";
    case HandoffPhase::Committing:               return "committing";
    case HandoffPhase::Completed:                return "completed";
    case HandoffPhase::Aborted:                  return "aborted";
    case HandoffPhase::Failed:                   return "failed";
    }
    return "unknown";
}

Handoff::Handoff(
    std::string operationId,
    crosslink::net::PlayerSessionPtr session,
    crosslink::ServerId source,
    crosslink::ServerId target
)
: mOperationId(std::move(operationId)), mSession(std::move(session)), mSource(std::move(source)), mTarget(std::move(target)) {}

bool Handoff::finished() const noexcept { return isTerminal(phase()); }

crosslink::net::ConnectionPtr Handoff::targetLeg() const {
    std::lock_guard lock{mMutex};
    return mTargetLeg;
}

void Handoff::setTargetLeg(crosslink::net::ConnectionPtr leg) {
    std::lock_guard lock{mMutex};
    mTargetLeg = std::move(leg);
}

void Handoff::extendDeadline(std::chrono::seconds window) noexcept {
    mDeadline.store(std::chrono::steady_clock::now() + window);
}

bool Handoff::expired() const noexcept { return std::chrono::steady_clock::now() > mDeadline.load(); }

void Handoff::setFailure(std::string reason) {
    std::lock_guard lock{mMutex};
    mFailure = std::move(reason);
}

std::string Handoff::failure() const {
    std::lock_guard lock{mMutex};
    return mFailure;
}

// ---- coordinator --------------------------------------------------------

HandoffCoordinator::HandoffCoordinator(crosslink::Gateway& gateway, TransferConfig const& config)
: mGateway(gateway), mConfig(config) {}

HandoffCoordinator::~HandoffCoordinator() { stop(); }

crosslink::control::AgentChannelPtr HandoffCoordinator::agentFor(crosslink::ServerId const& server) const {
    return mGateway.agents().forServer(server);
}

crosslink::control::Json HandoffCoordinator::callAgent(
    crosslink::control::AgentChannelPtr const& agent,
    std::string_view kind,
    crosslink::control::Json payload,
    Handoff const& handoff
) const {
    if (!agent) return {};
    payload[std::string{protocol::fields::operationId}] = handoff.operationId();
    const auto reply = agent->request(kind, std::move(payload), std::chrono::seconds(mConfig.agentTimeoutSeconds));
    if (!reply) {
        log().warn(
            "handoff {}: agent '{}' did not answer '{}': {}",
            handoff.operationId(),
            agent->server().str(),
            kind,
            reply.error().message
        );
        return {};
    }
    return *reply;
}

crosslink::Result<std::shared_ptr<Handoff>> HandoffCoordinator::request(
    std::string_view identityKey,
    std::string_view playerName,
    crosslink::ServerId const& target
) {
    if (target.empty()) return std::unexpected(crosslink::Error{"a target server is required"});

    auto session = mGateway.sessions().findByIdentity(identityKey);
    if (!session && !playerName.empty()) session = mGateway.sessions().findByName(playerName);
    if (!session) {
        return std::unexpected(crosslink::Error{"the player is not connected through this gateway"});
    }

    const auto source = session->currentServer();
    if (source == target) {
        return std::unexpected(crosslink::Error{std::format("the player is already on '{}'", target.str())});
    }
    if (!mGateway.servers().has(target)) {
        return std::unexpected(crosslink::Error{std::format("unknown target server '{}'", target.str())});
    }

    auto state = transferSession(*session);
    if (!state->replayable()) {
        return std::unexpected(crosslink::Error{"the player has not finished logging in yet"});
    }
    if (state->handoffActive()) {
        return std::unexpected(crosslink::Error{"a handoff is already running for this player"});
    }

    const auto targetAgent = agentFor(target);
    if (mConfig.requireTargetAgent && !targetAgent) {
        return std::unexpected(
            crosslink::Error{std::format("target '{}' has no agent attached, refusing an uncoordinated transfer", target.str())}
        );
    }

    auto handoff = std::make_shared<Handoff>(protocol::makeOperationId(), session, source, target);
    handoff->setPhase(HandoffPhase::Prewarming);
    handoff->extendDeadline(std::chrono::seconds(mConfig.prewarmTimeoutSeconds));
    state->setHandoff(handoff);
    {
        std::lock_guard lock{mMutex};
        mActive.push_back(handoff);
    }

    log().info(
        "handoff {}: '{}' -> '{}' for player '{}'",
        handoff->operationId(),
        source.str(),
        target.str(),
        session->identity().name
    );

    // Open the target leg without making it current: the player keeps playing on
    // the source while the target logs the gateway in.
    crosslink::net::AttachOptions options;
    options.makeCurrent = false;
    options.closePrevious = false;
    options.waitForConnection = true;
    options.connectTimeout = std::chrono::milliseconds(static_cast<long long>(mConfig.prewarmTimeoutSeconds) * 500);

    auto leg = session->openBackend(target, options);
    if (!leg) {
        abort(handoff, std::format("cannot reach '{}': {}", target.str(), leg.error().message));
        return std::unexpected(leg.error());
    }
    handoff->setTargetLeg(*leg);

    // Replay the client's own RequestNetworkSettings so the target announces its
    // compression; the login replay follows once those settings arrive.
    const auto networkSettingsRequest = state->networkSettingsRequest();
    if (auto sent = (*leg)->send(crosslink::ByteSpan{networkSettingsRequest}, false); !sent) {
        abort(handoff, std::format("cannot send RequestNetworkSettings to '{}': {}", target.str(), sent.error().message));
        return std::unexpected(sent.error());
    }

    if (targetAgent) {
        auto payload = crosslink::control::Json::object();
        payload[std::string{protocol::fields::xuid}] = session->identity().xuid;
        payload[std::string{protocol::fields::playerName}] = session->identity().name;
        payload[std::string{protocol::fields::source}] = source.str();
        callAgent(targetAgent, protocol::handoffBind, std::move(payload), *handoff);
    }
    return handoff;
}

void HandoffCoordinator::targetReady(std::shared_ptr<Handoff> const& handoff) {
    if (!handoff || handoff->finished()) return;
    if (handoff->phase() != HandoffPhase::Prewarming) return;
    handoff->setPhase(HandoffPhase::Prepared);
    handoff->extendDeadline(std::chrono::seconds(mConfig.bindTimeoutSeconds));
    log().info("handoff {}: target '{}' is ready, binding", handoff->operationId(), handoff->target().str());

    // Everything below talks to agents and may block, so it runs off the packet
    // dispatch thread.
    std::thread([this, handoff] { runBindPhase(handoff); }).detach();
}

void HandoffCoordinator::runBindPhase(std::shared_ptr<Handoff> handoff) {
    const auto session = handoff->session();
    if (!session) {
        abort(handoff, "the player session disappeared");
        return;
    }
    auto state = transferSession(*session);

    // 1. Freeze the player on the source, so nothing mutates state twice.
    if (mConfig.freezeSourcePlayer) {
        if (const auto sourceAgent = agentFor(handoff->source())) {
            auto payload = crosslink::control::Json::object();
            payload[std::string{protocol::fields::xuid}] = session->identity().xuid;
            payload[std::string{protocol::fields::playerName}] = session->identity().name;
            payload[std::string{protocol::fields::target}] = handoff->target().str();
            const auto reply = callAgent(sourceAgent, protocol::handoffPrepare, std::move(payload), *handoff);
            if (reply.contains(std::string{protocol::fields::accepted}) && !reply[std::string{protocol::fields::accepted}].get<bool>()) {
                abort(handoff, "the source server refused to freeze the player");
                return;
            }
        }
    }

    // 2. Let the source save and release the player.
    if (const auto sourceAgent = agentFor(handoff->source())) {
        auto payload = crosslink::control::Json::object();
        payload[std::string{protocol::fields::xuid}] = session->identity().xuid;
        payload[std::string{protocol::fields::playerName}] = session->identity().name;
        payload[std::string{protocol::fields::target}] = handoff->target().str();
        callAgent(sourceAgent, protocol::handoffDetach, std::move(payload), *handoff);
    }
    handoff->setPhase(HandoffPhase::Detached);

    // 3. Make the target the current backend and drop the source leg.
    const auto targetLeg = handoff->targetLeg();
    if (!targetLeg) {
        abort(handoff, "the target leg disappeared before binding");
        return;
    }
    const auto sourceLeg = session->backend();
    handoff->setPhase(HandoffPhase::Binding);
    session->setCurrentBackend(targetLeg);
    if (sourceLeg) session->closeBackend(sourceLeg);

    state->setBackendRuntimeId(handoff->targetRuntimeId);
    state->setClientGameType(handoff->targetGameType);

    // 4. If the target spawned the player in another dimension, the client has to
    //    load it before it will accept the target's world.
    const auto clientDimension = state->clientDimension();
    if (clientDimension != handoff->targetDimension) {
        crosslink::proto::ChangeDimensionPacket changeDimension{handoff->targetDimension, handoff->targetPosition, false};
        if (auto sent = session->sendToClient(changeDimension, false); !sent) {
            abort(handoff, std::format("cannot start the client dimension load: {}", sent.error().message));
            return;
        }
        state->setClientDimension(handoff->targetDimension);
        handoff->dimensionBridgeActive.store(true);
        handoff->setPhase(HandoffPhase::WaitingForLoadingScreen);
        log().info(
            "handoff {}: bridging dimension {} -> {}",
            handoff->operationId(),
            clientDimension,
            handoff->targetDimension
        );
    }

    // 5. Hand the client the target's world entry, then tell the target the client
    //    finished spawning and replay its init packets.
    if (!handoff->startGamePacket.empty()) {
        auto startGame = mGateway.codecs().wrap(crosslink::Bytes{handoff->startGamePacket});
        if (startGame) {
            auto& packet = **startGame;
            if (auto sent = session->sendToClient(packet, false); !sent) {
                abort(handoff, std::format("cannot deliver the target StartGame: {}", sent.error().message));
                return;
            }
            handoff->startGameDelivered.store(true);
        } else {
            log().warn("handoff {}: cannot reuse the target StartGame: {}", handoff->operationId(), startGame.error().message);
            (void)session->sendToClient(crosslink::ByteSpan{handoff->startGamePacket}, false);
            handoff->startGameDelivered.store(true);
        }
    }

    crosslink::proto::SetLocalPlayerAsInitializedPacket initialized{handoff->targetRuntimeId};
    (void)session->sendToBackend(initialized, false);

    for (const auto id : {
             crosslink::proto::PacketId::ClientCacheStatus,
             crosslink::proto::PacketId::UpdateClientOptions,
             crosslink::proto::PacketId::ServerboundPackSettingChange,
             crosslink::proto::PacketId::RequestChunkRadius,
         }) {
        const auto cached = state->clientInitPackets();
        const auto found = cached.find(id);
        if (found == cached.end()) continue;
        (void)session->sendToBackend(crosslink::ByteSpan{found->second}, false);
    }

    crosslink::proto::LoadingScreenPacket loadingEnd{crosslink::proto::LoadingScreenType::EndLoadingScreen};
    (void)session->sendToBackend(loadingEnd, false);

    if (handoff->targetGameType != crosslink::GameType::Undefined) {
        crosslink::proto::SetPlayerGameTypePacket gameType{handoff->targetGameType};
        (void)session->sendToClient(gameType, false);
        crosslink::proto::SetPlayerInventoryOptionsPacket inventory{handoff->targetGameType};
        (void)session->sendToClient(inventory, false);
    }

    if (!handoff->dimensionBridgeActive.load()) runCommitPhase(handoff);
}

void HandoffCoordinator::clientLoadingStarted(std::shared_ptr<Handoff> const& handoff) {
    if (!handoff || handoff->finished()) return;
    handoff->clientLoadingStarted.store(true);
    handoff->extendDeadline(std::chrono::seconds(mConfig.bindTimeoutSeconds));
    log().debug("handoff {}: the client started its loading screen", handoff->operationId());
}

void HandoffCoordinator::clientLoadingEnded(std::shared_ptr<Handoff> const& handoff) {
    if (!handoff || handoff->finished()) return;
    handoff->dimensionBridgeActive.store(false);
    handoff->clientLoadingStarted.store(false);
    log().debug("handoff {}: the client finished loading", handoff->operationId());
    std::thread([this, handoff] { runCommitPhase(handoff); }).detach();
}

void HandoffCoordinator::runCommitPhase(std::shared_ptr<Handoff> handoff) {
    if (handoff->finished()) return;
    const auto session = handoff->session();
    if (!session) {
        retire(handoff);
        return;
    }

    handoff->setPhase(HandoffPhase::Committing);

    // Whatever the source held back is now safe to show.
    const auto released = session->releaseDeferred(crosslink::net::Flow::ToClient);
    if (released != 0) log().debug("handoff {}: released {} deferred packet(s)", handoff->operationId(), released);

    if (const auto targetAgent = agentFor(handoff->target())) {
        auto payload = crosslink::control::Json::object();
        payload[std::string{protocol::fields::xuid}] = session->identity().xuid;
        payload[std::string{protocol::fields::playerName}] = session->identity().name;
        payload[std::string{protocol::fields::source}] = handoff->source().str();
        callAgent(targetAgent, protocol::handoffCommit, std::move(payload), *handoff);
    }

    handoff->setPhase(HandoffPhase::Completed);
    log().info(
        "handoff {}: '{}' is now on '{}'",
        handoff->operationId(),
        session->identity().name,
        handoff->target().str()
    );
    retire(handoff);
}

void HandoffCoordinator::abort(std::shared_ptr<Handoff> const& handoff, std::string reason) {
    if (!handoff || handoff->finished()) return;
    handoff->setFailure(reason);
    handoff->setPhase(HandoffPhase::Aborted);

    log().warn("handoff {}: aborted in phase '{}': {}", handoff->operationId(), phaseName(handoff->phase()), reason);

    const auto session = handoff->session();
    if (session) {
        // Drop the target leg; the source stays current, so the player never sees
        // the attempt.
        if (const auto targetLeg = handoff->targetLeg()) {
            if (session->backend() == targetLeg) {
                // The switch already happened: there is nothing to roll back to, so
                // the honest answer is to disconnect rather than leave the player on
                // a half-bound world.
                session->disconnectClient("the transfer failed after the source server released the player");
            } else {
                session->closeBackend(targetLeg);
            }
        }
        session->clearDeferred(crosslink::net::Flow::ToClient);
        session->clearDeferred(crosslink::net::Flow::ToBackend);

        if (const auto sourceAgent = agentFor(handoff->source())) {
            auto payload = crosslink::control::Json::object();
            payload[std::string{protocol::fields::reason}] = reason;
            payload[std::string{protocol::fields::xuid}] = session->identity().xuid;
            payload[std::string{protocol::fields::playerName}] = session->identity().name;
            callAgent(sourceAgent, protocol::handoffAbort, std::move(payload), *handoff);
        }
    }
    retire(handoff);
}

void HandoffCoordinator::retire(std::shared_ptr<Handoff> const& handoff) {
    {
        std::lock_guard lock{mMutex};
        std::erase_if(mActive, [&handoff](auto const& candidate) { return candidate == handoff; });
    }
    if (const auto session = handoff->session()) {
        auto state = transferSession(*session);
        if (state->handoff() == handoff) state->clearHandoff();
    }
}

std::shared_ptr<Handoff> HandoffCoordinator::activeFor(crosslink::net::PlayerSession& session) const {
    std::lock_guard lock{mMutex};
    for (auto const& handoff : mActive) {
        if (handoff->session() == session.shared_from_this()) return handoff;
    }
    return nullptr;
}

std::vector<std::shared_ptr<Handoff>> HandoffCoordinator::active() const {
    std::lock_guard lock{mMutex};
    return mActive;
}

void HandoffCoordinator::start() {
    mStopping.store(false);
    mWatchdog = std::thread([this] { watchdogLoop(); });
}

void HandoffCoordinator::stop() noexcept {
    mStopping.store(true);
    if (mWatchdog.joinable()) mWatchdog.join();
}

void HandoffCoordinator::watchdogLoop() {
    while (!mStopping.load()) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        for (auto const& handoff : active()) {
            if (handoff->expired()) abort(handoff, std::format("phase '{}' timed out", phaseName(handoff->phase())));
        }
    }
}

} // namespace crosslink_transfer
