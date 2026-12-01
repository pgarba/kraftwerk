// Advanced SIMD: auto-vectorized loops (-O3) and arm_neon.h intrinsics.
// Built freestanding (clang's own headers).
#include <arm_neon.h>
#include <stdint.h>

// Loops the vectorizer turns into NEON.
int32_t sum_i32(const int32_t *p, int n) {
  int32_t s = 0;
  for (int i = 0; i < (n & 63); ++i) s += p[i];
  return s;
}
void saxpy(float *y, const float *x, float a, int n) {
  for (int i = 0; i < (n & 63); ++i) y[i] = a * x[i] + y[i];
}
int64_t dot_i16(const int16_t *a, const int16_t *b, int n) {
  int64_t s = 0;
  for (int i = 0; i < (n & 63); ++i) s += (int32_t)a[i] * b[i];
  return s;
}
uint8_t max_u8(const uint8_t *p, int n) {
  uint8_t m = 0;
  for (int i = 0; i < (n & 127); ++i) m = p[i] > m ? p[i] : m;
  return m;
}
int count_eq(const uint8_t *p, uint8_t c, int n) {
  int k = 0;
  for (int i = 0; i < (n & 127); ++i) k += p[i] == c;
  return k;
}
void widen_u8(uint16_t *d, const uint8_t *s, int n) {
  for (int i = 0; i < (n & 63); ++i) d[i] = (uint16_t)(s[i] << 3) + 1;
}
void narrow_sat(uint8_t *d, const int32_t *s, int n) {
  for (int i = 0; i < (n & 63); ++i) {
    int32_t v = s[i] >> 4;
    d[i] = v < 0 ? 0 : v > 255 ? 255 : (uint8_t)v;
  }
}
double sum_f64(const double *p, int n) {
  double s = 0;
  for (int i = 0; i < (n & 31); ++i) s += p[i] * p[i];
  return s;
}

// Intrinsics: permutes, lanes, tables, structure loads, compares.
uint64_t perms(const uint8_t *p) {
  uint8x16_t a = vld1q_u8(p), b = vld1q_u8(p + 16);
  uint8x16_t z = vzip1q_u8(a, b), u = vuzp2q_u8(a, b), t = vtrn1q_u8(a, b);
  uint8x16_t e = vextq_u8(a, b, 5), r = vrev64q_u8(a);
  uint8x16_t x = veorq_u8(veorq_u8(z, u), veorq_u8(t, veorq_u8(e, r)));
  return vgetq_lane_u64(vreinterpretq_u64_u8(x), 0) ^
         vgetq_lane_u64(vreinterpretq_u64_u8(x), 1);
}
uint64_t table(const uint8_t *p, const uint8_t *idx) {
  uint8x16x2_t t = vld1q_u8_x2(p);
  uint8x16_t r = vqtbl2q_u8(t, vld1q_u8(idx));
  uint8x16_t s = vqtbx1q_u8(r, t.val[1], vandq_u8(vld1q_u8(idx + 16), vdupq_n_u8(31)));
  return vgetq_lane_u64(vreinterpretq_u64_u8(s), 0) + vaddvq_u8(s);
}
void deinterleave(float *out, const float *rgb, int n) {
  for (int i = 0; i < (n & 7); ++i) {
    float32x4x3_t v = vld3q_f32(rgb + 12 * i);
    vst1q_f32(out + 4 * i, vaddq_f32(vmulq_n_f32(v.val[0], 0.25f),
                                     vfmaq_f32(v.val[2], v.val[1], v.val[1])));
  }
}
void interleave(uint16_t *out, const uint16_t *a, const uint16_t *b) {
  uint16x8x2_t v = {{vld1q_u16(a), vshrq_n_u16(vld1q_u16(b), 3)}};
  vst2q_u16(out, v);
}
uint32_t lanes(uint32x4_t v, uint32_t x) {
  v = vsetq_lane_u32(x, v, 2);
  uint32x4_t d = vdupq_laneq_u32(v, 1);
  uint32x4_t m = vmlaq_laneq_u32(v, d, v, 3);
  return vgetq_lane_u32(m, 0) ^ vmaxvq_u32(m) ^ vgetq_lane_u32(vcgtq_u32(m, d), 2);
}
int32_t shifts(int32x4_t v, int32x4_t c) {
  int32x4_t s = vshlq_s32(v, c);
  uint32x4_t u = vshlq_u32(vreinterpretq_u32_s32(v), vnegq_s32(c));
  return vaddvq_s32(vaddq_s32(s, vreinterpretq_s32_u32(u))) + vaddvq_s32(vsraq_n_s32(v, v, 7));
}
uint64_t movis(void) {
  uint32x4_t a = vdupq_n_u32(0x1200), b = vmvnq_u32(vdupq_n_u32(0x34));
  uint64x2_t c = vdupq_n_u64(0xff00ff0000ff00ffull);
  return vgetq_lane_u64(vreinterpretq_u64_u32(veorq_u32(a, b)), 1) ^ vgetq_lane_u64(c, 0);
}
float fpvec(float32x4_t a, float32x4_t b) {
  float32x4_t m = vmaxnmq_f32(vminq_f32(a, b), vabsq_f32(vsubq_f32(a, b)));
  int32x4_t i = vcvtq_s32_f32(vmulq_f32(m, vdupq_n_f32(3.0f)));
  return vaddvq_f32(vcvtq_f32_s32(i)) + vpadds_f32(vget_low_f32(m));
}
