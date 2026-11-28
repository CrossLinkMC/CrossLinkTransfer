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
    mClientGameType = gameType;
}

crosslink::Result<> TransferSession::synchronizeGameType(crosslink::GameType gameType) {
    std::lock_guard lock{mMutex};
    const auto session = mSession.lock();
    if (!session) return std::unexpected(crosslink::Error{"the player session disappeared"});
    crosslink::proto::SetPlayerGameTypePacket mode{gameType};
    crosslink::proto::SetPlayerInventoryOptionsPacket inventory{gameType};
    CROSSLINK_PROPAGATE(session->sendToClient(mode));
    CROSSLINK_PROPAGATE(session->sendToClient(inventory));
    mClientGameType = gameType;
    return {};
}

crosslink::GameType TransferSession::clientGameType() const {
    std::lock_guard lock{mMutex};
    return mClientGameType;
}

void TransferSession::beginDimensionLoad(std::int32_t dimension, std::optional<std::uint32_t> loadingScreenId) {
    std::lock_guard lock{mMutex};
    mClientDimension = dimension;
    mDimensionLoadActive = true;
    mLoadingScreenStarted = false;
    mLoadingScreenId = loadingScreenId;
    mBeforeLoadingStart.clear();
    mDeferredActors.clear();
    mDimensionQueuedBytes = 0;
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
        SetPlayerGameTypePacket mode{mClientGameType};
        SetPlayerInventoryOptionsPacket inventory{mClientGameType};
        if (mClientGameType != crosslink::GameType::Undefined && mClientGameType != crosslink::GameType::Default) {
            CROSSLINK_PROPAGATE(session->sendToClient(mode));
            CROSSLINK_PROPAGATE(session->sendToClient(inventory));
        }
    } else if (auto* mode = asOrNull<SetPlayerGameTypePacket>(packet)) {
        CROSSLINK_PROPAGATE(mode->decode());
        mClientGameType = mode->gameType();
        session->gateway().logger().debug(
            "session {}: delivered target game type {} from '{}'",
            session->id().str(), static_cast<int>(mClientGameType), session->currentServer().str()
        );
        SetPlayerInventoryOptionsPacket inventory{mClientGameType};
        CROSSLINK_PROPAGATE(session->sendToClient(inventory));
    } else if (auto* respawn = asOrNull<RespawnPacket>(packet)) {
        CROSSLINK_PROPAGATE(respawn->decode());
        if (!mDimensionLoadActive && respawn->state() == RespawnState::ReadyToSpawn && mBackendRuntimeId != 0) {
            RespawnPacket ready{RespawnState::ClientReadyToSpawn, respawn->position(), mBackendRuntimeId};
            CROSSLINK_PROPAGATE(session->sendToBackend(ready));
        }
    }
    return {};
}

crosslink::Result<bool> TransferSession::handleLoadingScreen(crosslink::proto::LoadingScreenPacket& packet) {
    std::lock_guard lock{mMutex};
    CROSSLINK_PROPAGATE(packet.decode());
    if (!mDimensionLoadActive) return false;
    const auto id = packet.loadingScreenId();
    if (mLoadingScreenId && id && *mLoadingScreenId != *id) return false;
    using crosslink::proto::LoadingScreenType;
    if (packet.type() != LoadingScreenType::StartLoadingScreen && packet.type() != LoadingScreenType::EndLoadingScreen) {
        return false;
    }
    const auto session = mSession.lock();
    if (!session) return std::unexpected(crosslink::Error{"the player session disappeared"});
    CROSSLINK_PROPAGATE(session->sendToBackend(packet));
    auto pending = std::move(mBeforeLoadingStart);
    mBeforeLoadingStart.clear();
    if (packet.type() == LoadingScreenType::StartLoadingScreen) {
        mLoadingScreenStarted = true;
    } else {
        mDimensionLoadActive = false;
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
    return true;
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
