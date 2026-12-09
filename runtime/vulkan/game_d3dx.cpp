#include "game_d3dx.h"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace mgr::vulkan {
namespace {
constexpr int32_t invalid = static_cast<int32_t>(0x8876086c),
                  unavailable = static_cast<int32_t>(0x8876086a);
template <class T> T *ptr(uint32_t address) {
  return reinterpret_cast<T *>(static_cast<uintptr_t>(address));
}
uint32_t read32(const void *p) {
  uint32_t value;
  std::memcpy(&value, p, 4);
  return value;
}
uint16_t read16(const void *p) {
  uint16_t value;
  std::memcpy(&value, p, 2);
  return value;
}
float asfloat(uint32_t value) { return std::bit_cast<float>(value); }
void identity(float *p) {
  std::fill(p, p + 16, 0.0f);
  p[0] = p[5] = p[10] = p[15] = 1;
}
void multiply(float *out, const float *a, const float *b) {
  float v[16];
  for (int i = 0; i < 4; ++i)
    for (int j = 0; j < 4; ++j) {
      float x = 0;
      for (int k = 0; k < 4; ++k)
        x += a[i * 4 + k] * b[k * 4 + j];
      v[i * 4 + j] = x;
    }
  std::memcpy(out, v, sizeof(v));
}
void quat_product(float *out, const float *a, const float *b) {
  float v[4] = {a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1],
                a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0],
                a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3],
                a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2]};
  std::memcpy(out, v, sizeof(v));
}
void rotation_quaternion(float *out, const float *q) {
  float x = q[0], y = q[1], z = q[2], w = q[3];
  identity(out);
  out[0] = 1 - 2 * (y * y + z * z);
  out[1] = 2 * (x * y + z * w);
  out[2] = 2 * (x * z - y * w);
  out[4] = 2 * (x * y - z * w);
  out[5] = 1 - 2 * (x * x + z * z);
  out[6] = 2 * (y * z + x * w);
  out[8] = 2 * (x * z + y * w);
  out[9] = 2 * (y * z - x * w);
  out[10] = 1 - 2 * (x * x + y * y);
}
bool math(MgrGraphicsCall &c) {
  auto *out = ptr<float>(c.args[0]);
  auto *a = ptr<const float>(c.args[1]);
  auto *b = ptr<const float>(c.args[2]);
  if (!out) {
    c.result = 0;
    return true;
  }
  switch (c.method) {
  case 0:
  case 3:
  case 5: {
    float angle = asfloat(c.args[1]), s = std::sin(angle), v = std::cos(angle);
    identity(out);
    if (c.method == 0) {
      out[5] = out[10] = v;
      out[6] = s;
      out[9] = -s;
    } else if (c.method == 3) {
      out[0] = out[10] = v;
      out[2] = -s;
      out[8] = s;
    } else {
      out[0] = out[5] = v;
      out[1] = s;
      out[4] = -s;
    }
    break;
  }
  case 1:
    multiply(out, a, b);
    break;
  case 2:
  case 9:
  case 14: {
    float v[4] = {};
    float w = c.method == 2 ? 0 : (c.method == 14 ? a[3] : 1);
    for (int j = 0; j < 4; ++j)
      v[j] = a[0] * b[j] + a[1] * b[4 + j] + a[2] * b[8 + j] + w * b[12 + j];
    if (c.method == 9) {
      for (int j = 0; j < 3; ++j)
        v[j] /= v[3];
    }
    std::memcpy(out, v, c.method == 14 ? 16 : 12);
    break;
  }
  case 6: {
    float v[3] = {a[0], a[1], a[2]};
    float l = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (l > 0)
      for (auto &x : v)
        x /= l;
    else
      std::fill(v, v + 3, 0);
    std::memcpy(out, v, sizeof(v));
    break;
  }
  case 7:
  case 12: {
    float x = a[0], y = a[1], z = a[2], l = std::sqrt(x * x + y * y + z * z);
    if (l > 0) {
      x /= l;
      y /= l;
      z /= l;
    }
    float angle = asfloat(c.args[2]);
    float q[4] = {x * std::sin(angle / 2), y * std::sin(angle / 2),
                  z * std::sin(angle / 2), std::cos(angle / 2)};
    if (c.method == 7) {
      float s = std::sin(angle), v = std::cos(angle), t = 1 - v;
      identity(out);
      out[0] = x * x * t + v;
      out[1] = x * y * t + z * s;
      out[2] = x * z * t - y * s;
      out[4] = x * y * t - z * s;
      out[5] = y * y * t + v;
      out[6] = y * z * t + x * s;
      out[8] = x * z * t + y * s;
      out[9] = y * z * t - x * s;
      out[10] = z * z * t + v;
    } else
      std::memcpy(out, q, sizeof(q));
    break;
  }
  case 8: {
    float v[16];
    for (int i = 0; i < 4; ++i)
      for (int j = 0; j < 4; ++j)
        v[i * 4 + j] = a[j * 4 + i];
    std::memcpy(out, v, sizeof(v));
    break;
  }
  case 10:
  case 11: {
    float x = asfloat(c.args[1]), y = asfloat(c.args[2]),
          z = asfloat(c.args[3]);
    identity(out);
    if (c.method == 10) {
      out[12] = x;
      out[13] = y;
      out[14] = z;
    } else {
      out[0] = x;
      out[5] = y;
      out[10] = z;
    }
    break;
  }
  case 13: {
    float q1[4], q2[4];
    std::memcpy(q1, a, 16);
    std::memcpy(q2, b, 16);
    float dot = 0;
    for (int i = 0; i < 4; ++i)
      dot += q1[i] * q2[i];
    if (dot < 0) {
      dot = -dot;
      for (auto &x : q2)
        x = -x;
    }
    float t = asfloat(c.args[3]), k1 = 1 - t, k2 = t;
    if (dot < .999f) {
      float angle = std::acos(std::clamp(dot, -1.0f, 1.0f)),
            s = std::sin(angle);
      k1 = std::sin((1 - t) * angle) / s;
      k2 = std::sin(t * angle) / s;
    }
    for (int i = 0; i < 4; ++i)
      out[i] = q1[i] * k1 + q2[i] * k2;
    break;
  }
  case 15: {
    float q[4];
    std::memcpy(q, a, 16);
    rotation_quaternion(out, q);
    break;
  }
  case 16: {
    float m[16], q[4];
    std::memcpy(m, a, sizeof(m));
    float tr = m[0] + m[5] + m[10];
    if (tr > 0) {
      float s = std::sqrt(tr + 1);
      q[3] = s / 2;
      s = .5f / s;
      q[0] = (m[6] - m[9]) * s;
      q[1] = (m[8] - m[2]) * s;
      q[2] = (m[1] - m[4]) * s;
    } else {
      int i = m[5] > m[0] ? 1 : 0;
      if (m[10] > m[i * 4 + i])
        i = 2;
      int j = (i + 1) % 3, k = (j + 1) % 3;
      float s = std::sqrt(
          std::max(0.0f, 1 + m[i * 4 + i] - m[j * 4 + j] - m[k * 4 + k]));
      q[i] = s / 2;
      s = s ? 0.5f / s : 0;
      q[j] = (m[i * 4 + j] + m[j * 4 + i]) * s;
      q[k] = (m[i * 4 + k] + m[k * 4 + i]) * s;
      q[3] = (m[j * 4 + k] - m[k * 4 + j]) * s;
    }
    std::memcpy(out, q, 16);
    break;
  }
  case 17: {
    float q[4];
    std::memcpy(q, a, 16);
    float n = 0;
    for (float v : q)
      n += v * v;
    for (int i = 0; i < 4; ++i)
      out[i] = (i == 3 ? q[i] : -q[i]) / n;
    break;
  }
  case 18: {
    float q1[4], q2[4];
    std::memcpy(q1, a, 16);
    std::memcpy(q2, b, 16);
    quat_product(out, q2, q1);
    break;
  }
  case 22: {
    auto *input = ptr<const float>(c.args[2]);
    double m[4][8];
    for (int i = 0; i < 4; ++i)
      for (int j = 0; j < 8; ++j)
        m[i][j] = j < 4 ? input[i * 4 + j] : (j - 4 == i ? 1 : 0);
    double det = 1;
    int sign = 1;
    for (int col = 0; col < 4; ++col) {
      int pivot = col;
      for (int row = col + 1; row < 4; ++row)
        if (std::abs(m[row][col]) > std::abs(m[pivot][col]))
          pivot = row;
      if (m[pivot][col] == 0) {
        if (c.args[1])
          *ptr<float>(c.args[1]) = 0;
        c.result = 0;
        return true;
      }
      if (pivot != col) {
        for (int j = 0; j < 8; ++j)
          std::swap(m[pivot][j], m[col][j]);
        sign = -sign;
      }
      double v = m[col][col];
      det *= v;
      for (int j = 0; j < 8; ++j)
        m[col][j] /= v;
      for (int row = 0; row < 4; ++row)
        if (row != col) {
          double f = m[row][col];
          for (int j = 0; j < 8; ++j)
            m[row][j] -= f * m[col][j];
        }
    }
    if (c.args[1])
      *ptr<float>(c.args[1]) = static_cast<float>(det * sign);
    for (int i = 0; i < 4; ++i)
      for (int j = 0; j < 4; ++j)
        out[i * 4 + j] = static_cast<float>(m[i][j + 4]);
    break;
  }
  default:
    return false;
  }
  c.result = static_cast<int32_t>(c.args[0]);
  return true;
}
} // namespace
struct GameD3dx::Impl {
  struct Constant {
    uint32_t name = 0, regset = 0, index = 0, count = 0, cls = 0, type = 0,
             rows = 0, columns = 0, elements = 0, members = 0, defaults = 0;
  };
  struct Table {
    uint32_t low = 0, size = 0, version = 0, creator = 0;
    std::vector<Constant> constants;
    void *user = nullptr;
    void (*free_low)(void *, uint32_t) = nullptr;
    Table() = default;
    Table(const Table &) = delete;
    Table &operator=(const Table &) = delete;
    Table(Table &&other) noexcept
        : low(std::exchange(other.low, 0)), size(other.size),
          version(other.version), creator(other.creator),
          constants(std::move(other.constants)), user(other.user),
          free_low(other.free_low) {}
    Table &operator=(Table &&) = delete;
    ~Table() {
      if (low)
        free_low(user, low);
    }
  };
  GameD3dxCallbacks cb;
  std::map<uint32_t, Table> tables;
  uint32_t next_id = 1, scratch = 0;
  std::mutex mutex;
  explicit Impl(GameD3dxCallbacks callbacks) : cb(callbacks) {
    if (!cb.allocate_low || !cb.make_object || !cb.dispatch || !cb.free_low)
      throw std::invalid_argument("D3DX callbacks incomplete");
  }
  ~Impl() {
    if (scratch)
      cb.free_low(cb.user, scratch);
  }
  uint32_t temp() {
    if (!scratch)
      scratch = cb.allocate_low(cb.user, 65536);
    if (!scratch)
      throw std::bad_alloc();
    return scratch;
  }
  int32_t device(uint32_t slot, std::initializer_list<uint32_t> words,
                 uint32_t kind = MGR_GFX_DEVICE) {
    MgrGraphicsCall c{};
    c.version = 1;
    c.kind = kind;
    c.method = slot;
    c.argc = words.size();
    std::copy(words.begin(), words.end(), c.args);
    cb.dispatch(cb.user, c);
    return c.result;
  }
  uint32_t table_id(uint32_t shell) {
    return ptr<MgrGraphicsObject>(shell)->id;
  }
  Constant *constant(Table &t, uint32_t handle, uint32_t &element,
                     bool *single = nullptr) {
    element = 0;
    if (single)
      *single = false;
    if (!handle)
      return nullptr;
    if ((handle & 0xff000000) == 0xd0000000) {
      uint32_t index = (handle & 0x7fff) - 1;
      element = (handle >> 16) & 255;
      if (single)
        *single = bool(handle & 0x8000);
      return index < t.constants.size() &&
                     element < std::max(1u, t.constants[index].elements)
                 ? &t.constants[index]
                 : nullptr;
    }
    const char *name = ptr<const char>(handle);
    std::string lookup(name);
    size_t bracket = lookup.find('[');
    if (bracket != std::string::npos && lookup.back() == ']') {
      std::string number =
          lookup.substr(bracket + 1, lookup.size() - bracket - 2);
      if (number.empty() ||
          number.find_first_not_of("0123456789") != std::string::npos)
        return nullptr;
      unsigned long index = std::stoul(number);
      if (index > 255)
        return nullptr;
      element = static_cast<uint32_t>(index);
      if (single)
        *single = true;
      lookup.resize(bracket);
    }
    for (auto &c : t.constants)
      if (lookup == ptr<const char>(t.low + c.name) &&
          element < std::max(1u, c.elements))
        return &c;
    return nullptr;
  }
  uint32_t handle(Table &t, Constant *c, uint32_t e = 0, bool single = false) {
    return 0xd0000000u | (e << 16) | (single ? 0x8000 : 0) |
           uint32_t(c - t.constants.data() + 1);
  }
  bool shader_table(MgrGraphicsCall &call) {
    uint32_t input = call.args[0], output = call.args[1];
    if (!input || !output) {
      call.result = invalid;
      return true;
    }
    *ptr<uint32_t>(output) = 0;
    const uint32_t *words = ptr<const uint32_t>(input);
    uint32_t version = words[0];
    if (version != 0xfffe0300 && version != 0xffff0300) {
      call.result = invalid;
      return true;
    }
    for (size_t offset = 1; offset < 1024 * 1024;) {
      uint32_t token = words[offset], op = token & 65535;
      if (op == 65535)
        break;
      if (op == 65534) {
        uint32_t n = token >> 16 & 0x7fff;
        if (n && words[offset + 1] == 0x42415443) {
          uint32_t bytes = (n - 1) * 4;
          const uint8_t *b =
              reinterpret_cast<const uint8_t *>(words + offset + 2);
          if (bytes < 28) {
            call.result = invalid;
            return true;
          }
          uint32_t count = read32(b + 12), infos = read32(b + 16);
          if (count > 4096 || uint64_t(infos) + count * 20 > bytes) {
            call.result = invalid;
            return true;
          }
          Table t;
          t.user = cb.user;
          t.free_low = cb.free_low;
          t.low = cb.allocate_low(cb.user, bytes);
          if (!t.low)
            throw std::bad_alloc();
          t.size = bytes;
          t.version = read32(b + 8);
          t.creator = read32(b + 4);
          if (t.creator >= bytes) {
            call.result = invalid;
            return true;
          }
          std::memcpy(ptr<void>(t.low), b, bytes);
          for (uint32_t i = 0; i < count; ++i) {
            const uint8_t *v = b + infos + i * 20;
            Constant c;
            c.name = read32(v);
            c.regset = read16(v + 4);
            c.index = read16(v + 6);
            c.count = read16(v + 8);
            uint32_t type = read32(v + 12);
            c.defaults = read32(v + 16);
            if (c.name >= bytes || type + 16 > bytes || c.defaults >= bytes) {
              call.result = invalid;
              return true;
            }
            c.cls = read16(b + type);
            c.type = read16(b + type + 2);
            c.rows = read16(b + type + 4);
            c.columns = read16(b + type + 6);
            c.elements = read16(b + type + 8);
            c.members = read16(b + type + 10);
            t.constants.push_back(c);
          }
          uint32_t id = next_id++,
                   shell = cb.make_object(cb.user, MGR_GFX_CONSTANTTABLE, id);
          if (!shell) {
            call.result = static_cast<int32_t>(0x8007000e);
            return true;
          }
          tables.emplace(id, std::move(t));
          *ptr<uint32_t>(output) = shell;
          call.result = shell ? 0 : static_cast<int32_t>(0x8007000e);
          return true;
        }
        offset += 1 + n;
      } else {
        uint32_t n = token >> 24 & 15;
        if (!n && op != 0 && op != 28 && op != 29 && op != 39 && op != 42 &&
            op != 43 && op != 44) {
          call.result = invalid;
          return true;
        }
        offset += 1 + n;
      }
    }
    // No invented reflection table when the bytecode contains no CTAB.
    call.result = static_cast<int32_t>(0x88760b59); // D3DXERR_INVALIDDATA
    return true;
  }
  int32_t upload(Table &t, Constant &c, uint32_t element, uint32_t device_shell,
                 const uint32_t *source, uint32_t values, bool matrix = false,
                 bool transpose = false, bool single = false) {
    if (c.regset == 3)
      return 0;
    uint32_t elements = single ? 1 : std::max(1u, c.elements) - element;
    uint32_t count = single ? c.count / std::max(1u, c.elements) : c.count;
    if (count > 256 || c.rows > 4 || c.columns > 4 || c.members)
      return unavailable;
    uint32_t words = count * (c.regset == 0 ? 1 : 4);
    std::vector<uint32_t> data(words, 0);
    if (matrix) {
      uint32_t each = c.cls == 3 ? c.columns : c.rows;
      uint32_t requested = std::min(elements, values);
      count = each * requested;
      data.assign(count * 4, 0);
      for (uint32_t e = 0; e < requested; ++e)
        for (uint32_t r = 0; r < c.rows; ++r)
          for (uint32_t col = 0; col < c.columns; ++col) {
            uint32_t src = e * 16 + (transpose ? col * 4 + r : r * 4 + col),
                     dst = (e * each + (c.cls == 3 ? col : r)) * 4 +
                           (c.cls == 3 ? r : col);
            data[dst] = source[src];
          }
    } else {
      uint32_t per = std::max(1u, c.rows * c.columns);
      uint32_t used = std::min(values, elements * per);
      for (uint32_t i = 0; i < used; ++i) {
        uint32_t e = i / per, j = i % per, dst;
        if (c.regset == 0)
          dst = i;
        else if (c.cls == 3)
          dst = (e * c.columns + j % c.columns) * 4 + j / c.columns;
        else if (c.cls == 2)
          dst = (e * c.rows + j / c.columns) * 4 + j % c.columns;
        else
          dst = e * 4 + j;
        if (dst < data.size())
          data[dst] = source[i];
      }
    }
    uint32_t low = temp();
    std::memcpy(ptr<void>(low), data.data(), data.size() * 4);
    bool vertex = (t.version >> 16) == 0xfffe;
    uint32_t slot = vertex ? 94 : 109;
    if (c.regset == 1)
      slot += 2;
    if (c.regset == 0)
      slot += 4;
    uint32_t reg = c.index + element * (c.count / std::max(1u, c.elements));
    return device(slot, {device_shell, reg, low, count});
  }
  bool constant_table(MgrGraphicsCall &call) {
    auto it = tables.find(table_id(call.args[0]));
    if (it == tables.end()) {
      call.result = invalid;
      return true;
    }
    Table &t = it->second;
    uint32_t method = call.method;
    call.result = 0;
    if (method == 3) {
      call.result = t.low;
      return true;
    }
    if (method == 4) {
      call.result = t.size;
      return true;
    }
    if (method == 5) {
      if (!call.args[1]) {
        call.result = invalid;
        return true;
      }
      auto *out = ptr<uint32_t>(call.args[1]);
      out[0] = t.creator ? t.low + t.creator : 0;
      out[1] = t.version;
      out[2] = t.constants.size();
      return true;
    }
    if (method == 8) {
      uint32_t index = call.args[2];
      call.result = !call.args[1] && index < t.constants.size()
                        ? handle(t, &t.constants[index])
                        : 0;
      return true;
    }
    if (method == 9) {
      uint32_t e = 0;
      bool single = false;
      auto *c = constant(t, call.args[2], e, &single);
      call.result = c ? handle(t, c, e, single) : 0;
      return true;
    }
    uint32_t element = 0;
    bool single = false;
    auto *c = method == 11 ? nullptr
                           : constant(t, call.args[method >= 12 ? 2 : 1],
                                      element, &single);
    if (method == 10) {
      uint32_t index = call.args[2];
      call.result = c && index < (single ? 1 : std::max(1u, c->elements))
                        ? handle(t, c, element + index, true)
                        : 0;
      return true;
    }
    if (method == 7) {
      call.result = c && c->regset == 3 ? c->index : UINT32_MAX;
      return true;
    }
    if (method == 6) {
      if (!c || !call.args[3]) {
        call.result = invalid;
        return true;
      }
      uint32_t capacity = *ptr<uint32_t>(call.args[3]);
      *ptr<uint32_t>(call.args[3]) = 1;
      if (call.args[2] && capacity) {
        uint32_t *d = ptr<uint32_t>(call.args[2]);
        uint32_t elements = single ? 1 : std::max(1u, c->elements);
        uint32_t record[] = {
            t.low + c->name,
            c->regset,
            c->index + element * (c->count / std::max(1u, c->elements)),
            single ? c->count / std::max(1u, c->elements) : c->count,
            c->cls,
            c->type,
            c->rows,
            c->columns,
            elements,
            c->members,
            c->rows * c->columns * elements * 4,
            c->defaults ? t.low + c->defaults +
                              element * (c->count / std::max(1u, c->elements)) *
                                  (c->regset == 0 ? 4 : 16)
                        : 0};
        std::memcpy(d, record, sizeof(record));
      }
      return true;
    }
    if (method == 11) {
      for (auto &v : t.constants)
        if (v.defaults && v.regset < 3) {
          uint32_t n = v.count * (v.regset == 0 ? 1 : 4);
          uint32_t low = temp();
          if (v.defaults + n * 4 > t.size) {
            call.result = invalid;
            return true;
          }
          std::memcpy(ptr<void>(low), ptr<void>(t.low + v.defaults), n * 4);
          uint32_t slot = (t.version >> 16) == 0xfffe ? 94 : 109;
          if (v.regset == 1)
            slot += 2;
          if (v.regset == 0)
            slot += 4;
          call.result = device(slot, {call.args[1], v.index, low, v.count});
          if (call.result < 0)
            return true;
        }
      return true;
    }
    if (method < 12 || method > 26 || !c) {
      call.result = invalid;
      return true;
    }
    const uint32_t *source = nullptr;
    uint32_t values = 0;
    bool matrix = method >= 21, transpose = method >= 24;
    std::vector<uint32_t> converted;
    if (method == 13 || method == 15 || method == 17) {
      source = &call.args[3];
      values = 1;
    } else {
      source = ptr<const uint32_t>(call.args[3]);
      values = method == 12                   ? call.args[4] / 4
               : method == 19                 ? 4
               : method == 20                 ? call.args[4] * 4
               : method == 21 || method == 24 ? 1
                                              : call.args[4];
    }
    if (!source) {
      call.result = invalid;
      return true;
    }
    if (method == 23 || method == 26) {
      uint32_t matrices = std::min(values, 64u);
      converted.resize(matrices * 16);
      for (uint32_t i = 0; i < matrices; ++i)
        std::memcpy(converted.data() + i * 16, ptr<void>(source[i]), 64);
      source = converted.data();
      values = matrices;
    }
    // SetBool/Int/Float families convert to the table's declared register
    // domain.
    if (method >= 13 && method <= 18) {
      converted.resize(values);
      uint32_t source_type = method <= 14 ? 1 : method <= 16 ? 2 : 3;
      for (uint32_t i = 0; i < values; ++i) {
        float value = source_type == 3 ? std::bit_cast<float>(source[i])
                      : source_type == 1
                          ? float(source[i] != 0)
                          : float(static_cast<int32_t>(source[i]));
        converted[i] = c->regset == 0   ? uint32_t(value != 0)
                       : c->regset == 1 ? uint32_t(static_cast<int32_t>(value))
                                        : std::bit_cast<uint32_t>(value);
      }
      source = converted.data();
    }
    call.result = upload(t, *c, element, call.args[1], source, values, matrix,
                         transpose, single);
    return true;
  }
  bool texture(MgrGraphicsCall &c) {
    if (c.method == 21) {
      uint32_t width = c.args[1] >= 0xffffff00u ? 256 : c.args[1];
      uint32_t height = c.args[2] >= 0xffffff00u ? 256 : c.args[2];
      uint32_t levels = c.args[3] >= 0xffffff00u ? 0 : c.args[3];
      uint32_t format = c.args[5] ? c.args[5] : 21;
      c.result = device(23, {c.args[0], width, height, levels, c.args[4],
                             format, c.args[6], c.args[7], 0});
      return true;
    }
    bool cube = c.method == 19;
    uint32_t src = c.args[1], size = c.args[2];
    if (!src || size < 128) {
      c.result = invalid;
      return true;
    }
    const uint8_t *b = ptr<const uint8_t>(src);
    auto u = [&](size_t o) { return read32(b + o); };
    if (u(0) != 0x20534444 || u(4) != 124 || u(76) != 32) {
      std::fprintf(stderr,
                   "[MGR Vulkan D3DX] unsupported image magic=%08x size=%u\n",
                   u(0), size);
      c.result = unavailable;
      return true;
    }
    uint32_t width = u(16), height = u(12), mips = std::max(1u, u(28)),
             format = 0, bits = 0;
    uint32_t code = u(84);
    if (u(80) & 4) {
      format = code;
      if (code == 0x31545844)
        bits = 4;
      else if (code == 0x32545844 || code == 0x33545844 || code == 0x34545844 ||
               code == 0x35545844)
        bits = 8;
      else if (code >= 111 && code <= 116) {
        static const uint32_t fb[] = {16, 32, 64, 32, 64, 128};
        bits = fb[code - 111];
      } else {
        c.result = unavailable;
        return true;
      }
    } else {
      bits = u(88);
      if (bits == 32 && u(92) == 0x00ff0000 && u(96) == 0x0000ff00 &&
          u(100) == 0x000000ff)
        format = u(104) ? 21 : 22;
      else if (bits == 32 && u(92) == 0x000000ff && u(96) == 0x0000ff00 &&
               u(100) == 0x00ff0000)
        format = u(104) ? 32 : 33;
      else if (bits == 24 && u(92) == 0x00ff0000 && u(96) == 0x0000ff00 &&
               u(100) == 0x000000ff && !u(104))
        format = 20; // Source is tightly packed BGR24, including tiny mip rows.
      else if (bits == 16 && u(92) == 0xf800 && u(96) == 0x07e0 &&
               u(100) == 0x001f)
        format = 23;
      else if (bits == 16 && u(92) == 0x0f00 && u(104) == 0xf000)
        format = 26;
      else if (bits == 8 && (u(80) & 0x20000))
        format = 50;
      else {
        c.result = unavailable;
        return true;
      }
    }
    if (!width || !height || width > 16384 || height > 16384 || mips > 16) {
      c.result = invalid;
      return true;
    }
    const uint32_t source_format = format;
    const bool expand_bgr24 = bits == 24 && format == 20;
    uint32_t requested_format = c.args[cube ? 6 : 7];
    if (expand_bgr24) {
      // Vulkan/native upload support uses BGRA8. Expansion is lossless and
      // supplies the D3D9 implicit alpha-one of RGB24/XRGB textures.
      if (requested_format && requested_format != UINT32_MAX &&
          requested_format != 20 && requested_format != 21 &&
          requested_format != 22) {
        c.result = unavailable;
        return true;
      }
      format = requested_format == 21 ? 21 : 22;
    }
    if (!expand_bgr24 && requested_format && requested_format != UINT32_MAX &&
        requested_format != format) {
      std::fprintf(stderr,
                   "[MGR Vulkan D3DX] format conversion %u -> %u unsupported\n",
                   format, requested_format);
      c.result = unavailable;
      return true;
    }
    uint32_t requested_width = c.args[3],
             requested_height = cube ? requested_width : c.args[4];
    if ((requested_width && requested_width < 0xffffff00u &&
         requested_width != width) ||
        (requested_height && requested_height < 0xffffff00u &&
         requested_height != height)) {
      c.result = unavailable;
      return true;
    }
    uint32_t wanted = c.args[cube ? 4 : 5];
    if (!wanted || wanted >= 0xffffff00u)
      wanted = mips;
    wanted = std::min(wanted, mips);
    uint32_t info = c.args[cube ? 11 : 12], out = c.args[cube ? 13 : 14];
    if (!out) {
      c.result = invalid;
      return true;
    }
    *ptr<uint32_t>(out) = 0;
    bool bc = code == 0x31545844 || code == 0x32545844 || code == 0x33545844 ||
              code == 0x34545844 || code == 0x35545844;
    uint32_t faces = cube ? 6 : 1;
    if (cube && (width != height || !(u(112) & 0x200))) {
      c.result = invalid;
      return true;
    }
    size_t required = 128;
    for (uint32_t face = 0; face < faces; ++face)
      for (uint32_t mip = 0; mip < mips; ++mip) {
        uint32_t w = std::max(1u, width >> mip),
                 h = std::max(1u, height >> mip);
        uint32_t row =
            bc ? ((w + 3) / 4) * (bits == 4 ? 8 : 16) : (w * bits + 7) / 8;
        uint32_t rows = bc ? (h + 3) / 4 : h;
        required += size_t(row) * rows;
        if (required > size) {
          c.result = invalid;
          return true;
        }
      }
    if (info) {
      uint32_t values[] = {width,         height,         1, mips,
                           source_format, cube ? 5u : 3u, 4};
      std::memcpy(ptr<void>(info), values, sizeof(values));
    }
    uint32_t low = temp(), object = 0;
    *ptr<uint32_t>(low) = 0;
    c.result = cube ? device(25, {c.args[0], width, wanted, c.args[5], format,
                                  c.args[7], low, 0})
                    : device(23, {c.args[0], width, height, wanted, c.args[6],
                                  format, c.args[8], low, 0});
    if (c.result < 0)
      return true;
    object = *ptr<uint32_t>(low);
    if (!object) {
      c.result = invalid;
      return true;
    }
    size_t offset = 128;
    if (cube && !(u(112) & 0x200)) {
      c.result = invalid;
      return true;
    }
    for (uint32_t face = 0; face < faces; ++face)
      for (uint32_t mip = 0; mip < mips; ++mip) {
        uint32_t w = std::max(1u, width >> mip),
                 h = std::max(1u, height >> mip);
        uint32_t row =
            bc ? ((w + 3) / 4) * (bits == 4 ? 8 : 16) : (w * bits + 7) / 8;
        uint32_t rows = bc ? (h + 3) / 4 : h;
        size_t bytes = size_t(row) * rows;
        if (offset + bytes > size) {
          c.result = invalid;
          return true;
        }
        if (mip < wanted) {
          uint32_t locked = low + 16;
          std::memset(ptr<void>(locked), 0, 8);
          c.result =
              cube ? device(19, {object, face, mip, locked, 0, 0}, MGR_GFX_CUBE)
                   : device(19, {object, mip, locked, 0, 0}, MGR_GFX_TEXTURE);
          if (c.result < 0)
            return true;
          uint32_t pitch = *ptr<uint32_t>(locked),
                   data = *ptr<uint32_t>(locked + 4);
          uint32_t destination_row = expand_bgr24 ? w * 4 : row;
          if (!data || pitch < destination_row) {
            c.result = invalid;
            return true;
          }
          for (uint32_t y = 0; y < rows; ++y) {
            auto *destination = ptr<uint8_t>(data) + size_t(y) * pitch;
            const auto *source = b + offset + size_t(y) * row;
            if (expand_bgr24) {
              for (uint32_t x = 0; x < w; ++x) {
                destination[x * 4] = source[x * 3];
                destination[x * 4 + 1] = source[x * 3 + 1];
                destination[x * 4 + 2] = source[x * 3 + 2];
                destination[x * 4 + 3] = 255;
              }
            } else
              std::memcpy(destination, source, row);
          }
          c.result = cube ? device(20, {object, face, mip}, MGR_GFX_CUBE)
                          : device(20, {object, mip}, MGR_GFX_TEXTURE);
          if (c.result < 0)
            return true;
        }
        offset += bytes;
      }
    *ptr<uint32_t>(out) = object;
    c.result = 0;
    return true;
  }
};
GameD3dx::GameD3dx(GameD3dxCallbacks callbacks)
    : impl_(std::make_unique<Impl>(callbacks)) {}
GameD3dx::~GameD3dx() = default;
bool GameD3dx::try_pure_math(MgrGraphicsCall &call) {
  if (call.kind != MGR_GFX_D3DX || call.method == 4 || call.method == 19 ||
      call.method == 20 || call.method == 21)
    return false;
  return math(call);
}
bool GameD3dx::dispatch(MgrGraphicsCall &call) {
  if (try_pure_math(call))
    return true;
  if (call.kind != MGR_GFX_D3DX && call.kind != MGR_GFX_CONSTANTTABLE)
    return false;
  std::lock_guard lock(impl_->mutex);
  try {
    if (call.kind == MGR_GFX_CONSTANTTABLE)
      return impl_->constant_table(call);
    if (call.method == 20)
      return impl_->shader_table(call);
    return impl_->texture(call);
  } catch (const std::exception &e) {
    std::fprintf(stderr, "[MGR Vulkan D3DX] %s\n", e.what());
    call.result = invalid;
    return true;
  }
}
void GameD3dx::release(uint32_t id) {
  std::lock_guard lock(impl_->mutex);
  impl_->tables.erase(id);
}
} // namespace mgr::vulkan
