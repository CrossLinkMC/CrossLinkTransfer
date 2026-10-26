#pragma once

// Control-plane vocabulary shared by the gateway plugin and the backend agents.
//
// The gateway host only frames and routes these messages; every kind below is
// owned by this plugin and by the LeviLamina agent plugins on each BDS.

#include <crosslink/CrossLink.hpp>

#include <string_view>

namespace crosslink_transfer::protocol {

/// Agent -> gateway. Asks for a player to be moved to another server.
inline constexpr std::string_view transferRequest = "crosslink.transfer.request";
/// Gateway -> agent that currently hosts the player: stop mutating this player.
inline constexpr std::string_view handoffPrepare = "crosslink.handoff.prepare";
/// Gateway -> source agent: save and release the player.
inline constexpr std::string_view handoffDetach = "crosslink.handoff.detach";
/// Gateway -> target agent: the player is arriving, restore its state.
inline constexpr std::string_view handoffBind = "crosslink.handoff.bind";
/// Gateway -> target agent: the handoff succeeded, commit exactly once.
inline constexpr std::string_view handoffCommit = "crosslink.handoff.commit";
/// Gateway -> source agent: the handoff failed, unfreeze and keep the player.
inline constexpr std::string_view handoffAbort = "crosslink.handoff.abort";
/// Gateway -> agent: which servers exist and which one is the lobby.
inline constexpr std::string_view topology = "crosslink.topology";

/// Payload field names, kept in one place so both sides cannot drift apart.
namespace fields {
inline constexpr std::string_view operationId = "operationId";
inline constexpr std::string_view xuid = "xuid";
inline constexpr std::string_view playerName = "playerName";
inline constexpr std::string_view identity = "identity";
inline constexpr std::string_view source = "source";
inline constexpr std::string_view target = "target";
inline constexpr std::string_view reason = "reason";
inline constexpr std::string_view phase = "phase";
inline constexpr std::string_view position = "position";
inline constexpr std::string_view dimension = "dimension";
inline constexpr std::string_view accepted = "accepted";
} // namespace fields

/// Builds a fresh operation id. Every step of a handoff carries it, so an agent
/// can make its handling idempotent and ignore a stale retry.
[[nodiscard]] std::string makeOperationId();

} // namespace crosslink_transfer::protocol
