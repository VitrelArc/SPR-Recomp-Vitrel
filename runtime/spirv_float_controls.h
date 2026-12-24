#pragma once
#include <stdint.h>

// A copy of module w (n words) that asks the driver to keep the sign of zero, infinities and NaN in 32-bit float
// arithmetic (spirv_float_controls.c). NULL when the module is malformed, has no entry point or asks for it already.
// Valid only where the device reports shaderSignedZeroInfNanPreserveFloat32; the caller checks that.
uint32_t *spirv_signed_zero(const uint32_t *w, uint64_t n, uint64_t *out_n);
