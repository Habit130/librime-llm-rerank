// float32 x bfloat16 matrix product for background.py, on ARM SME.
// It is loaded by the scorer process and never linked to Rime.
//
// Build it on the machine that runs it:
//   clang++ -mcpu=native -O3 -std=c++17 -dynamiclib kernels.cc -o kernels.dylib
//
// Rows of the left operand are packed in pairs along the reduction axis.
// One panel occupies two 16-column tiles. A 64-column group needs two panels.
#include <arm_sme.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>

#if !defined(__ARM_FEATURE_SME) || !defined(__ARM_FEATURE_BF16)
#error "This kernel needs native SME and bfloat16."
#endif

namespace {
constexpr int kMaxRows = 32;
constexpr int kMaxDepth = 3072;

inline uint16_t rounded(float x) {
  uint32_t bits;
  memcpy(&bits,&x,4);
  return static_cast<uint16_t>((bits + 0x7fffu + ((bits >> 16) & 1u)) >> 16);
}

__arm_locally_streaming __arm_new("za")
int multiply(const uint16_t *a, const uint16_t *b, float *y,
             int rows, int depth, int width) {
  if (svcntw() != 16) return 1;
  const auto pb = svptrue_b16();
  const auto ps = svptrue_b32();
  if (rows <= 16) {
    for (int col=0; col<width; col+=64) {
      const auto *lhs = a;
      const auto *first = b+col*depth;
      const auto *second = first+32*depth;
      svzero_za();
      #pragma clang loop unroll_count(4)
      for (int j=0; j<depth; j+=2) {
        const auto q = svreinterpret_bf16_u16(svld1_u16(pb,lhs));
        const auto w0 = svreinterpret_bf16_u16(svld1_u16(pb,first));
        const auto w1 = svreinterpret_bf16_u16(svld1_u16(pb,first+32));
        const auto w2 = svreinterpret_bf16_u16(svld1_u16(pb,second));
        const auto w3 = svreinterpret_bf16_u16(svld1_u16(pb,second+32));
        svmopa_za32_bf16_m(0,pb,pb,q,w0);
        svmopa_za32_bf16_m(1,pb,pb,q,w1);
        svmopa_za32_bf16_m(2,pb,pb,q,w2);
        svmopa_za32_bf16_m(3,pb,pb,q,w3);
        lhs+=32; first+=64; second+=64;
      }
      for (int r=0; r<rows; ++r) {
        auto* dst=y+width*r+col;
        svst1_hor_za32(0,r,ps,dst);
        svst1_hor_za32(1,r,ps,dst+16);
        svst1_hor_za32(2,r,ps,dst+32);
        svst1_hor_za32(3,r,ps,dst+48);
      }
    }
  } else {
    for (int col=0; col<width; col+=32) {
      const auto *lhs = a;
      const auto *rhs = b+col*depth;
      svzero_za();
      #pragma clang loop unroll_count(4)
      for (int j=0; j<depth; j+=2) {
        const auto q0=svreinterpret_bf16_u16(svld1_u16(pb,lhs));
        const auto q1=svreinterpret_bf16_u16(svld1_u16(pb,lhs+32));
        const auto w0=svreinterpret_bf16_u16(svld1_u16(pb,rhs));
        const auto w1=svreinterpret_bf16_u16(svld1_u16(pb,rhs+32));
        svmopa_za32_bf16_m(0,pb,pb,q0,w0);
        svmopa_za32_bf16_m(1,pb,pb,q0,w1);
        svmopa_za32_bf16_m(2,pb,pb,q1,w0);
        svmopa_za32_bf16_m(3,pb,pb,q1,w1);
        lhs+=64; rhs+=64;
      }
      for (int r=0; r<16; ++r) {
        auto* dst=y+width*r+col;
        svst1_hor_za32(0,r,ps,dst);
        svst1_hor_za32(1,r,ps,dst+16);
        if (r+16<rows) {
          svst1_hor_za32(2,r,ps,dst+width*16);
          svst1_hor_za32(3,r,ps,dst+width*16+16);
        }
      }
    }
  }
  return 0;
}
}  // namespace

extern "C" int project(const float *x, const uint16_t *w, float *y,
                      int m, int k, int n) {
  if (!x || !w || !y || m<1 || m>kMaxRows || k<64 || k>kMaxDepth ||
      k%64 || n<64 || n%64 || n>6144) return 2;
  const int height=m<=16 ? 16 : 32;
  alignas(64) uint16_t a[kMaxRows*kMaxDepth];
  // Include explicit zero rows to prevent accidental reads of uninitialized data.
  for (int j=0; j<k; j+=2) {
    auto* line = a+j*height;
    for (int i=0;i<m;++i) {
      line[2*i]=rounded(x[i*k+j]);
      line[2*i+1]=rounded(x[i*k+j+1]);
    }
    for (int i=m;i<height;++i) {
      line[2*i]=0;
      line[2*i+1]=0;
    }
  }
  return multiply(a,w,y,m,k,n);
}

// Unpack a 32 x 64 tile at a time, in the order multiply() reads it.
// Both the input and the output stay contiguous within a group. Keep the
// float32 product separate from the addition to match the reference packer.
extern "C" int pack_groups(const uint8_t* data, const float* scales,
                           const float* biases, uint16_t* packed,
                           int rows, int depth) {
#pragma clang fp contract(off)
  if (!data || !scales || !biases || !packed || rows < 64 || rows > 6144 ||
      rows % 64 || depth < 64 || depth > kMaxDepth || depth % 64)
    return 2;
  for (int row = 0; row < rows; row += 32) {
    for (int col = 0; col < depth; col += 64) {
      alignas(64) uint16_t tile[32][64];
      for (int i = 0; i < 32; ++i) {
        const int offset = (row + i) * depth + col;
        const float scale = scales[offset / 64];
        const float bias = biases[offset / 64];
        unsigned invalid = 0;
        for (int j = 0; j < 64; ++j) {
          const float value = data[offset + j] * scale + bias;
          invalid |= !__builtin_isfinite(value);
          tile[i][j] = rounded(value);
        }
        if (invalid) return 1;
      }
      auto* output = packed + row * depth + col * 32;
      for (int j = 0; j < 64; j += 2) {
        for (int i = 0; i < 32; ++i) {
          memcpy(output, &tile[i][j], 2 * sizeof(uint16_t));
          output += 2;
        }
      }
    }
  }
  return 0;
}
