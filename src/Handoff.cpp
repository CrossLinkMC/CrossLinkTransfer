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

crosslink::Result<> Handoff::forwardOrQueueTargetPacket(
    crosslink::net::PlayerSession& session, crosslink::Bytes packet, bool startGame
) {
    std::lock_guard lock{mMutex};
    if (finished()) return {};
    if (!mTargetPacketsReleased) {
        constexpr std::size_t maxPackets = 4096;
        constexpr std::size_t maxBytes = 64u * 1024u * 1024u;
        if (mTargetPackets.size() >= maxPackets || packet.size() > maxBytes - mTargetPacketBytes) {
            return std::unexpected(crosslink::Error{"the target world data exceeded the prewarm queue"});
        }
        mTargetPacketBytes += packet.size();
        mTargetPackets.emplace_back(std::move(packet), startGame);
        return {};
    }
    auto sent = transferSession(session)->deliverWorldPacket(std::move(packet), startGame);
    if (sent && startGame) startGameDelivered.store(true);
    return sent;
}

crosslink::Result<std::size_t> Handoff::releaseTargetPackets(crosslink::net::PlayerSession& session) {
    std::lock_guard lock{mMutex};
    std::size_t released = 0;
    for (auto const& [packet, startGame] : mTargetPackets) {
        if (startGame) {
            auto state = transferSession(session);
            const auto previous = state->clientRuntimeId();
            state->setRuntimeIds(targetRuntimeId, targetRuntimeId);
            state->setClientUniqueId(targetUniqueId);
            log().info(
                "handoff {}: adopting target runtime id {} (previous client id {})",
                operationId(), targetRuntimeId, previous
            );
        }
        auto sent = transferSession(session)->deliverWorldPacket(packet, startGame);
        if (!sent) return std::unexpected(sent.error());
        ++released;
        if (startGame) startGameDelivered.store(true);
    }
    mTargetPackets.clear();
    mTargetPacketBytes = 0;
    mTargetPacketsReleased = true;
    return released;
}

void Handoff::clearTargetPackets() {
    std::lock_guard lock{mMutex};
    mTargetPackets.clear();
    mTargetPacketBytes = 0;
    mTargetPacketsReleased = true;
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
    if (handoff->finished()) return;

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

    if (handoff->finished()) return;
    // 2. Let the source save and release the player.
    if (const auto sourceAgent = agentFor(handoff->source())) {
        auto payload = crosslink::control::Json::object();
        payload[std::string{protocol::fields::xuid}] = session->identity().xuid;
        payload[std::string{protocol::fields::playerName}] = session->identity().name;
        payload[std::string{protocol::fields::target}] = handoff->target().str();
        callAgent(sourceAgent, protocol::handoffDetach, std::move(payload), *handoff);
    }
    if (handoff->finished()) return;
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

    auto cleared = state->clearWorldEntities();
    if (!cleared) {
        abort(handoff, std::format("cannot clear source world entities: {}", cleared.error().message));
        return;
    }
    log().debug("handoff {}: removed {} source world entities", handoff->operationId(), *cleared);

    state->setClientGameType(handoff->targetGameType);

    // 4. If the target spawned the player in another dimension, the client has to
    //    load it before it will accept the target's world.
    const auto clientDimension = state->clientDimension();
    state->resetDimensionLoad();
    if (clientDimension != handoff->targetDimension) {
        static std::atomic_uint32_t nextLoadingScreenId{0x80000000u};
        handoff->loadingScreenId = nextLoadingScreenId.fetch_add(1);
        handoff->dimensionBridgeActive.store(true);
        handoff->setPhase(HandoffPhase::WaitingForLoadingScreen);
        state->beginDimensionLoad(handoff->targetDimension, handoff->loadingScreenId, true);
        crosslink::proto::ChangeDimensionPacket changeDimension{handoff->targetDimension, handoff->targetPosition, false};
        changeDimension.setLoadingScreenId(handoff->loadingScreenId);
        if (auto sent = session->sendToClient(changeDimension, false); !sent) {
            abort(handoff, std::format("cannot start the client dimension load: {}", sent.error().message));
            return;
        }
        log().info(
            "handoff {}: bridging dimension {} -> {}",
            handoff->operationId(),
            clientDimension,
            handoff->targetDimension
        );
    }

    // 5. Release the target's world entry and dependent packets in arrival order.
    //    Prewarming packets could not be forwarded by the core while this leg was
    //    not current, and later chunks may already be arriving on another thread.
    auto released = handoff->releaseTargetPackets(*session);
    if (!released) {
        abort(handoff, std::format("cannot deliver the target world data: {}", released.error().message));
        return;
    }
    log().debug("handoff {}: released {} ordered target packet(s)", handoff->operationId(), *released);

    crosslink::proto::SetLocalPlayerAsInitializedPacket initialized{handoff->targetRuntimeId};
    if (auto sent = session->sendToBackend(initialized, false); !sent) {
        abort(handoff, std::format("cannot initialize the target player: {}", sent.error().message));
        return;
    }

    for (const auto id : {
             crosslink::proto::PacketId::ClientCacheStatus,
             crosslink::proto::PacketId::UpdateClientOptions,
             crosslink::proto::PacketId::ServerboundPackSettingChange,
             crosslink::proto::PacketId::RequestChunkRadius,
         }) {
        const auto cached = state->clientInitPackets();
        const auto found = cached.find(id);
        if (found == cached.end()) continue;
        if (auto sent = session->sendToBackend(crosslink::ByteSpan{found->second}, false); !sent) {
            abort(handoff, std::format("cannot replay a client initialization packet: {}", sent.error().message));
            return;
        }
    }

    crosslink::proto::LoadingScreenPacket loadingEnd{crosslink::proto::LoadingScreenType::EndLoadingScreen};
    if (auto sent = session->sendToBackend(loadingEnd, false); !sent) {
        abort(handoff, std::format("cannot finish target loading: {}", sent.error().message));
        return;
    }

    handoff->bindingComplete.store(true);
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
    if (handoff->bindingComplete.load()) std::thread([this, handoff] { runCommitPhase(handoff); }).detach();
}

void HandoffCoordinator::runCommitPhase(std::shared_ptr<Handoff> handoff) {
    if (handoff->finished() || handoff->commitStarted.exchange(true)) return;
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
        const auto reply = callAgent(targetAgent, protocol::handoffCommit, std::move(payload), *handoff);
        if (!reply.value("accepted", false)) {
            abort(handoff, reply.value("reason", std::string{"the target agent did not confirm commit"}));
            return;
        }
        if (reply.contains("playerGameType")) {
            const auto gameType = static_cast<crosslink::GameType>(reply.value("playerGameType", -1));
            if (gameType != crosslink::GameType::Undefined && gameType != crosslink::GameType::Default) {
                if (auto sent = transferSession(*session)->synchronizeGameType(gameType); !sent) {
                    abort(handoff, sent.error().message);
                    return;
                }
                log().info("handoff {}: synchronized actual target game type {}", handoff->operationId(), static_cast<int>(gameType));
            }
        }
        if (reply.contains("interactionAbilities")) {
            log().info(
                "handoff {}: target permission {}, interaction abilities {} -> {}, rebuilt {}",
                handoff->operationId(),
                reply.value("permissionLevel", -1),
                reply.value("interactionAbilitiesBefore", std::string{}),
                reply.value("interactionAbilities", std::string{}),
                reply.value("permissionsRebuilt", false)
            );
        }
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
    handoff->clearTargetPackets();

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

void HandoffCoordinator::cancelClosedSession(crosslink::net::PlayerSession& session) {
    const auto handoff = activeFor(session);
    if (!handoff) return;
    handoff->setPhase(HandoffPhase::Aborted);
    handoff->clearTargetPackets();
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
