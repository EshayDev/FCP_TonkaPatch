#pragma once

#include "fcb.hpp"

namespace ndb {
    fcb::Node decode(std::span<const std::uint8_t> bytes);
    std::vector<std::uint8_t> encode(const fcb::Node &root);
} // namespace ndb
