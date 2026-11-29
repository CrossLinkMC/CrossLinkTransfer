#include "TransferSession.hpp"

namespace crosslink_transfer {
namespace {

bool isDimensionActorPacket(crosslink::proto::PacketId id) {
    using crosslink::proto::PacketId;
    switch (id) {
    case PacketId::ActorEvent:
    case PacketId::AddActor:
    case PacketId::AddPlayer:
    case PacketId::AddItemActor:
    case PacketId::Animate:
    case PacketId::MobArmorEquipment:
    case PacketId::MobEffect:
    case PacketId::MobEquipment:
    case PacketId::MoveActorAbsolute:
    case PacketId::MoveActorDelta:
    case PacketId::RemoveActor:
    case PacketId::SetActorData:
    case PacketId::SetActorLink:
    case PacketId::SetActorMotion:
    case PacketId::UpdateAttributes:
        return true;
    default:
        return false;
    }
}

} // namespace

TransferSession::TransferSession(crosslink::net::PlayerSessionPtr session) : mSession(std::move(session)) {}

void TransferSession::cacheLogin(crosslink::Bytes bytes) {
    std::lock_guard lock{mMutex};
    mLogin = std::move(bytes);
}

crosslink::Bytes TransferSession::login() const {
    std::lock_guard lock{mMutex};
    return mLogin;
}

void TransferSession::cacheNetworkSettingsRequest(crosslink::Bytes bytes) {
    std::lock_guard lock{mMutex};
    mNetworkSettingsRequest = std::move(bytes);
}

crosslink::Bytes TransferSession::networkSettingsRequest() const {
    std::lock_guard lock{mMutex};
    return mNetworkSettingsRequest;
}

void TransferSession::cacheClientInit(crosslink::proto::PacketId id, crosslink::Bytes bytes) {
    std::lock_guard lock{mMutex};
    mClientInit.insert_or_assign(id, std::move(bytes));
}

std::map<crosslink::proto::PacketId, crosslink::Bytes> TransferSession::clientInitPackets() const {
    std::lock_guard lock{mMutex};
    return mClientInit;
}

bool TransferSession::replayable() const {
    std::lock_guard lock{mMutex};
    return !mLogin.empty() && !mNetworkSettingsRequest.empty();
}

void TransferSession::setRuntimeIds(std::uint64_t clientRuntimeId, std::uint64_t backendRuntimeId) {
    std::lock_guard lock{mMutex};
    if (mInitialClientRuntimeId == 0) mInitialClientRuntimeId = clientRuntimeId;
    mClientRuntimeId = clientRuntimeId;
    mBackendRuntimeId = backendRuntimeId;
}

std::pair<std::uint64_t, std::uint64_t> TransferSession::runtimeIds() const {
    std::lock_guard lock{mMutex};
    return {mClientRuntimeId, mBackendRuntimeId};
}

std::uint64_t TransferSession::clientRuntimeId() const {
    std::lock_guard lock{mMutex};
    return mClientRuntimeId;
}

std::uint64_t TransferSession::initialClientRuntimeId() const {
    std::lock_guard lock{mMutex};
    return mInitialClientRuntimeId;
}

void TransferSession::setClientDimension(std::int32_t dimension) {
    std::lock_guard lock{mMutex};
    mClientDimension = dimension;
}

std::int32_t TransferSession::clientDimension() const {
    std::lock_guard lock{mMutex};
    return mClientDimension;
}

void TransferSession::setClientGameType(crosslink::GameType gameType) {
    std::lock_guard lock{mMutex};
    mPlayerGameType = gameType;
    mClientGameType = gameType == crosslink::GameType::Default ? mLevelGameType : gameType;
}

void TransferSession::setClientInputTick(std::uint64_t tick) {
    std::lock_guard lock{mMutex};
    mClientInputTick = tick;
}

crosslink::Result<> TransferSession::synchronizeGameType(crosslink::GameType gameType) {
    std::lock_guard lock{mMutex};
    const auto session = mSession.lock();
    if (!session) return std::unexpected(crosslink::Error{"the player session disappeared"});
    if (gameType == crosslink::GameType::Default) gameType = mLevelGameType;
    crosslink::proto::SetPlayerGameTypePacket mode{gameType};
    crosslink::proto::UpdatePlayerGameTypePacket update{gameType, mClientUniqueId, mClientInputTick};
    crosslink::proto::SetPlayerInventoryOptionsPacket inventory{gameType};
    CROSSLINK_PROPAGATE(session->sendToClient(mode));
    CROSSLINK_PROPAGATE(session->sendToClient(update));
    CROSSLINK_PROPAGATE(session->sendToClient(inventory));
    mClientGameType = gameType;
    return {};
}

crosslink::GameType TransferSession::clientGameType() const {
    std::lock_guard lock{mMutex};
    return mClientGameType;
}

void TransferSession::beginDimensionLoad(
    std::int32_t dimension, std::optional<std::uint32_t> loadingScreenId, bool gatewayInitiated
) {
    std::lock_guard lock{mMutex};
    mClientDimension = dimension;
    mDimensionLoadActive = true;
    mGatewayDimensionLoad = gatewayInitiated;
    mGatewayDimensionAckPending = gatewayInitiated;
    mLoadingScreenStarted = false;
    mLoadingScreenId = loadingScreenId;
    if (gatewayInitiated) mLastGatewayLoadingScreenId = loadingScreenId;
    mBeforeLoadingStart.clear();
    mDeferredActors.clear();
    mDimensionQueuedBytes = 0;
}

void TransferSession::resetDimensionLoad() {
    std::lock_guard lock{mMutex};
    mDimensionLoadActive = false;
    mGatewayDimensionLoad = false;
    mGatewayDimensionAckPending = false;
    mLoadingScreenStarted = false;
    mLoadingScreenId.reset();
    mBeforeLoadingStart.clear();
    mDeferredActors.clear();
    mDimensionQueuedBytes = 0;
}

bool TransferSession::consumeGatewayDimensionAck() {
    std::lock_guard lock{mMutex};
    if (!mGatewayDimensionAckPending && !mGatewayDimensionLoad) return false;
    mGatewayDimensionAckPending = false;
    return true;
}

bool TransferSession::gatewayDimensionLoadActive() const {
    std::lock_guard lock{mMutex};
    return mDimensionLoadActive && mGatewayDimensionLoad;
}

bool TransferSession::dimensionLoadActive() const {
    std::lock_guard lock{mMutex};
    return mDimensionLoadActive;
}

void TransferSession::setClientUniqueId(std::int64_t uniqueId) {
    std::lock_guard lock{mMutex};
    mClientUniqueId = uniqueId;
}

crosslink::Result<std::size_t> TransferSession::clearWorldEntities() {
    std::lock_guard lock{mMutex};
    const auto session = mSession.lock();
    if (!session) return std::unexpected(crosslink::Error{"the player session disappeared"});
    const auto count = mVisibleActors.size();
    for (const auto id : mVisibleActors) {
        if (id == mClientUniqueId) continue;
        const auto packet = crosslink::proto::makeRemoveActorPacket(id);
        CROSSLINK_PROPAGATE(session->sendToClient(crosslink::ByteSpan{packet}));
    }
    mVisibleActors.clear();
    return count;
}

crosslink::Result<> TransferSession::deliverWorldPacket(crosslink::Bytes bytes, bool startGame, crosslink::ServerId source) {
    std::lock_guard lock{mMutex};
    const auto session = mSession.lock();
    if (!session) return std::unexpected(crosslink::Error{"the player session disappeared"});
    if (!source.empty() && source != session->currentServer()) return {};
    auto wrapped = session->gateway().codecs().wrap(crosslink::Bytes{bytes});
    if (!wrapped) return std::unexpected(wrapped.error());
    auto& packet = **wrapped;
    using namespace crosslink::proto;

    if (auto* change = asOrNull<ChangeDimensionPacket>(packet)) {
        if (auto decoded = change->decode(); !decoded) return std::unexpected(decoded.error());
        if (change->dimension() != mClientDimension) {
            session->gateway().logger().debug(
                "session {}: backend dimension {} -> {} (loading id {})",
                session->id().str(), mClientDimension, change->dimension(), change->loadingScreenId().value_or(0)
            );
            beginDimensionLoad(change->dimension(), change->loadingScreenId());
        }
    }

    if (mDimensionLoadActive && !startGame && packet.id() != PacketId::ChangeDimension) {
        if (auto* chunk = asOrNull<LevelChunkPacket>(packet)) {
            if (auto decoded = chunk->decode(); !decoded) return std::unexpected(decoded.error());
            if (chunk->dimension() != mClientDimension) return {};
        }
        if (auto* chunk = asOrNull<SubChunkPacket>(packet)) {
            if (auto decoded = chunk->decode(); !decoded) return std::unexpected(decoded.error());
            if (chunk->dimension() != mClientDimension) return {};
        }
        auto* queue = !mLoadingScreenStarted ? &mBeforeLoadingStart
                    : isDimensionActorPacket(packet.id()) ? &mDeferredActors : nullptr;
        if (queue) {
            constexpr std::size_t maxBytes = 64u * 1024u * 1024u;
            if (mBeforeLoadingStart.size() + mDeferredActors.size() >= 4096
                || bytes.size() > maxBytes - mDimensionQueuedBytes) {
                return std::unexpected(crosslink::Error{"the dimension loading queue is full"});
            }
            mDimensionQueuedBytes += bytes.size();
            queue->push_back(std::move(bytes));
            return {};
        }
    }

    bool worldDefaultChanged = false;
    if (startGame) {
        if (auto* world = asOrNull<StartGamePacket>(packet)) {
            CROSSLINK_PROPAGATE(world->decode());
            mLevelGameType = world->levelGameType();
            mPlayerGameType = world->gameType();
            mClientGameType = world->effectiveGameType();
        }
    } else if (auto* level = asOrNull<SetDefaultGameTypePacket>(packet)) {
        CROSSLINK_PROPAGATE(level->decode());
        mLevelGameType = level->gameType();
        worldDefaultChanged = mPlayerGameType == crosslink::GameType::Default;
    } else if (auto* update = asOrNull<UpdatePlayerGameTypePacket>(packet)) {
        CROSSLINK_PROPAGATE(update->decode());
        if (update->uniqueId() == mClientUniqueId) {
            setClientGameType(update->gameType());
            if (update->gameType() != mClientGameType) {
                update->setGameType(mClientGameType);
                CROSSLINK_PROPAGATE(update->encode());
                bytes = update->bytes();
            }
        }
    } else if (auto* mode = asOrNull<SetPlayerGameTypePacket>(packet)) {
        CROSSLINK_PROPAGATE(mode->decode());
        setClientGameType(mode->gameType());
        if (mode->gameType() != mClientGameType) {
            mode->setGameType(mClientGameType);
            CROSSLINK_PROPAGATE(mode->encode());
            bytes = mode->bytes();
        }
    }

    if (auto* inventory = asOrNull<SetPlayerInventoryOptionsPacket>(packet)) {
        CROSSLINK_PROPAGATE(inventory->decode());
        inventory->setGameType(mClientGameType);
        CROSSLINK_PROPAGATE(inventory->encode());
        bytes = inventory->bytes();
    }

    CROSSLINK_PROPAGATE(session->sendToClient(crosslink::ByteSpan{bytes}));
    if (packet.id() == PacketId::AddActor || packet.id() == PacketId::AddPlayer
        || packet.id() == PacketId::AddItemActor || packet.id() == PacketId::RemoveActor) {
        auto uniqueId = actorUniqueId(packet);
        if (!uniqueId) return std::unexpected(uniqueId.error());
        if (*uniqueId) {
            if (packet.id() == PacketId::RemoveActor) mVisibleActors.erase(**uniqueId);
            else if (**uniqueId != mClientUniqueId) mVisibleActors.insert(**uniqueId);
        }
    }
    if (startGame) mActorSpawnsLogged = 0;
    if ((packet.id() == PacketId::AddActor || packet.id() == PacketId::AddPlayer || packet.id() == PacketId::AddItemActor)
        && mActorSpawnsLogged++ < 8) {
        session->gateway().logger().debug(
            "session {}: delivered entity spawn {} from '{}' ({} bytes)",
            session->id().str(), packetIdValue(packet.id()), session->currentServer().str(), bytes.size()
        );
    }
    if (startGame) {
        if (mClientGameType != crosslink::GameType::Undefined && mClientGameType != crosslink::GameType::Default) {
            CROSSLINK_PROPAGATE(synchronizeGameType(mClientGameType));
        }
    } else if (worldDefaultChanged) {
        CROSSLINK_PROPAGATE(synchronizeGameType(mLevelGameType));
    } else if (auto* update = asOrNull<UpdatePlayerGameTypePacket>(packet)) {
        if (update->uniqueId() == mClientUniqueId) {
            SetPlayerInventoryOptionsPacket inventory{mClientGameType};
            CROSSLINK_PROPAGATE(session->sendToClient(inventory));
        }
    } else if (asOrNull<SetPlayerGameTypePacket>(packet)) {
        session->gateway().logger().debug(
            "session {}: delivered target game type {} from '{}'",
            session->id().str(), static_cast<int>(mClientGameType), session->currentServer().str()
        );
        SetPlayerInventoryOptionsPacket inventory{mClientGameType};
        CROSSLINK_PROPAGATE(session->sendToClient(inventory));
    } else if (packet.id() == PacketId::UpdateAbilities || packet.id() == PacketId::UpdateAdventureSettings) {
        if (mClientGameType != crosslink::GameType::Undefined && mClientGameType != crosslink::GameType::Default) {
            SetPlayerInventoryOptionsPacket inventory{mClientGameType};
            CROSSLINK_PROPAGATE(session->sendToClient(inventory));
        }
    } else if (auto* respawn = asOrNull<RespawnPacket>(packet)) {
        CROSSLINK_PROPAGATE(respawn->decode());
        if (!mDimensionLoadActive && respawn->state() == RespawnState::ReadyToSpawn && mBackendRuntimeId != 0) {
            RespawnPacket ready{RespawnState::ClientReadyToSpawn, respawn->position(), mBackendRuntimeId};
            CROSSLINK_PROPAGATE(session->sendToBackend(ready));
        }
    }
    return {};
}

crosslink::Result<LoadingScreenResult> TransferSession::handleLoadingScreen(crosslink::proto::LoadingScreenPacket& packet) {
    std::lock_guard lock{mMutex};
    CROSSLINK_PROPAGATE(packet.decode());
    const auto id = packet.loadingScreenId();
    if (!mDimensionLoadActive) {
        if (id && mLastGatewayLoadingScreenId == id) return LoadingScreenResult::Ignored;
        return LoadingScreenResult::Forward;
    }
    if (mLoadingScreenId && id && *mLoadingScreenId != *id) return LoadingScreenResult::Ignored;
    using crosslink::proto::LoadingScreenType;
    if (packet.type() != LoadingScreenType::StartLoadingScreen && packet.type() != LoadingScreenType::EndLoadingScreen) {
        return LoadingScreenResult::Forward;
    }
    const auto session = mSession.lock();
    if (!session) return std::unexpected(crosslink::Error{"the player session disappeared"});
    if (!mGatewayDimensionLoad) CROSSLINK_PROPAGATE(session->sendToBackend(packet));
    session->gateway().logger().debug(
        "session {}: dimension {} loading {} (id {}, gateway {})",
        session->id().str(), mClientDimension, static_cast<int>(packet.type()), id.value_or(0), mGatewayDimensionLoad
    );
    auto pending = std::move(mBeforeLoadingStart);
    mBeforeLoadingStart.clear();
    const bool started = packet.type() == LoadingScreenType::StartLoadingScreen;
    if (started) {
        mLoadingScreenStarted = true;
    } else {
        mDimensionLoadActive = false;
        mGatewayDimensionLoad = false;
        mLoadingScreenStarted = false;
        mLoadingScreenId.reset();
        while (!mDeferredActors.empty()) {
            pending.push_back(std::move(mDeferredActors.front()));
            mDeferredActors.pop_front();
        }
    }
    for (auto& bytes : pending) {
        mDimensionQueuedBytes -= bytes.size();
        CROSSLINK_PROPAGATE(deliverWorldPacket(std::move(bytes)));
    }
    return started ? LoadingScreenResult::Started : LoadingScreenResult::Ended;
}

bool TransferSession::handoffActive() const {
    std::lock_guard lock{mMutex};
    return mHandoff != nullptr && !mHandoff->finished();
}

std::shared_ptr<Handoff> TransferSession::handoff() const {
    std::lock_guard lock{mMutex};
    return mHandoff;
}

void TransferSession::setHandoff(std::shared_ptr<Handoff> handoff) {
    std::lock_guard lock{mMutex};
    mHandoff = std::move(handoff);
}

void TransferSession::clearHandoff() {
    std::lock_guard lock{mMutex};
    mHandoff.reset();
}

std::shared_ptr<TransferSession> transferSession(crosslink::net::PlayerSession& session) {
    auto existing = session.typedState<TransferSession>(sessionStateKey);
    if (existing) return existing;
    // The session is always held by a shared_ptr in the registry, so this cannot
    // be called from a stack-allocated session.
    auto created = std::make_shared<TransferSession>(session.shared_from_this());
    session.setState(sessionStateKey, created);
    return created;
}

} // namespace crosslink_transfer
