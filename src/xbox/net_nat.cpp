// net_nat.cpp — the user-mode NAT's one translation unit (socket headers).
#include "xbox/net_nat.hpp"

namespace xbox {

std::unique_ptr<NetBackend> make_user_nat(NvNetState& nic) {
    auto nat = std::make_unique<UserNat>();
    nat->deliver = [&nic](const uint8_t* f, size_t n) { nic.deliver(f, n); };
    if (!nat->start()) return nullptr;
    return nat;
}

} // namespace xbox
