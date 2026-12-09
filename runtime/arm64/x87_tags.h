#pragma once
#include <cstdint>

namespace mgr::arm64 {
// FOP retains the low three bits of the x87 escape byte and the full ModR/M.
// These effects concern physical abridged tags. FINCSTP/FDECSTP rotate TOP
// without freeing or allocating any physical register.
enum class X87TagAction : uint8_t {
  None, Push, Pop, Pop2, Free, FreePop, Exchange, Store, StorePop
};
constexpr X87TagAction x87_tag_action(uint16_t fop) {
  const unsigned escape = (fop >> 8) & 7, modrm = fop & 255;
  const unsigned reg = (modrm >> 3) & 7;
  if ((modrm >> 6) != 3) {
    if ((escape == 0 || escape == 2 || escape == 4 || escape == 6) && reg == 3)
      return X87TagAction::Pop; // FCOMP/FICOMP memory operands.
    if ((escape == 1 || escape == 5) && reg == 0)
      return X87TagAction::Push; // FLD real32/real64.
    if ((escape == 1 || escape == 5) && reg == 3)
      return X87TagAction::Pop; // FSTP real32/real64.
    if (escape == 3) {
      if (reg == 0 || reg == 5) return X87TagAction::Push; // FILD32/FLD80.
      if (reg == 1 || reg == 3 || reg == 7) return X87TagAction::Pop;
    }
    if (escape == 5 && reg == 1) return X87TagAction::Pop; // FISTTP64.
    if (escape == 7) {
      if (reg == 0 || reg == 4 || reg == 5) return X87TagAction::Push;
      if (reg == 1 || reg == 3 || reg == 6 || reg == 7) return X87TagAction::Pop;
    }
    return X87TagAction::None;
  }
  if (escape == 1) {
    if (modrm >= 0xc0 && modrm <= 0xc7) return X87TagAction::Push;
    if (modrm >= 0xc8 && modrm <= 0xcf) return X87TagAction::Exchange;
    if ((modrm >= 0xe8 && modrm <= 0xee) || modrm == 0xf2 ||
        modrm == 0xf4 || modrm == 0xfb) return X87TagAction::Push;
    if (modrm == 0xf1 || modrm == 0xf3 || modrm == 0xf9)
      return X87TagAction::Pop;
  }
  if (escape == 0 && modrm >= 0xd8 && modrm <= 0xdf)
    return X87TagAction::Pop;
  if ((escape == 2 && modrm == 0xe9) || (escape == 6 && modrm == 0xd9))
    return X87TagAction::Pop2;
  if (escape == 5) {
    if (modrm >= 0xc0 && modrm <= 0xc7) return X87TagAction::Free;
    if (modrm >= 0xd0 && modrm <= 0xd7) return X87TagAction::Store;
    if (modrm >= 0xd8 && modrm <= 0xdf) return X87TagAction::StorePop;
    if (modrm >= 0xe8 && modrm <= 0xef) return X87TagAction::Pop;
  }
  if (escape == 6 && ((modrm >= 0xc0 && modrm <= 0xcf) || modrm >= 0xe0))
    return X87TagAction::Pop;
  if (escape == 7) {
    if (modrm >= 0xc0 && modrm <= 0xc7) return X87TagAction::FreePop;
    if (modrm >= 0xe8 && modrm <= 0xf7) return X87TagAction::Pop;
  }
  return X87TagAction::None;
}
} // namespace mgr::arm64
