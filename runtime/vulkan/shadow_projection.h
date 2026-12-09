#pragma once
#include <array>
#include <cmath>
#include <limits>
#include <optional>

namespace mgr::vulkan {
using ShadowProjectionRows = std::array<std::array<float, 4>, 6>;
// These are view clip denominator/numerator, light plane, light X/W/Y.
inline constexpr std::array<unsigned, 6> shadow_projection_rows{11,10,34,28,31,29};
inline constexpr unsigned shadow_projection_register_base = 208;

template<class Constants>
std::optional<ShadowProjectionRows> compose_shadow_projection(const Constants &pc) {
  ShadowProjectionRows result{};
  for (size_t row=0; row<result.size(); ++row) {
    for (size_t column=0; column<4; ++column) {
      double value=0;
      for (size_t k=0; k<4; ++k) {
        const float a=pc.c[shadow_projection_rows[row]][k];
        const float b=pc.c[12+k][column];
        if (!std::isfinite(a) || !std::isfinite(b)) return std::nullopt;
        value+=double(a)*double(b);
      }
      if (!std::isfinite(value) || std::abs(value)>std::numeric_limits<float>::max())
        return std::nullopt;
      result[row][column]=float(value);
    }
  }
  return result;
}
} // namespace mgr::vulkan
