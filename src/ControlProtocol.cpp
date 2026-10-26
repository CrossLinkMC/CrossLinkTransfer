#include "ControlProtocol.hpp"

#include <format>
#include <random>

namespace crosslink_transfer::protocol {

std::string makeOperationId() {
    static thread_local std::mt19937_64 random{std::random_device{}()};
    return std::format("{:016x}{:08x}", random(), static_cast<std::uint32_t>(random()));
}

} // namespace crosslink_transfer::protocol
