// Reversible, length-preserving byte transforms (format section 4).
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>

namespace amdc1 { namespace zxf {

enum Xf : uint8_t {
    XF_NONE = 0,
    XF_DELTA = 1,    // byte delta at distance k           (k = 1..4096)
    XF_XOR = 2,      // byte xor at distance k             (k = 1..4096)
    XF_SHUFFLE = 3,  // byte-plane transpose, record k     (k = 2..4096)
    XF_X86 = 5,      // E8/E9 call/jump relative->absolute (k = 0)
    XF_WDELTA = 6,   // little-endian word delta, width k  (k = 2, 4, 8)
};

struct XfStep {
    uint8_t id = XF_NONE;
    uint16_t k = 0;
};

bool xf_valid(const XfStep& s);
// in and out must not overlap; both hold n bytes.
void xf_fwd(const XfStep& s, const uint8_t* in, size_t n, uint8_t* out);
void xf_inv(const XfStep& s, const uint8_t* in, size_t n, uint8_t* out);
std::string xf_name(const XfStep* steps, unsigned count);

}}  // namespace amdc1::zxf
