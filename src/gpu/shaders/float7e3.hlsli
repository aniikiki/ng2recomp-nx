// 2_10_10_10_FLOAT (7e3) color as the EDRAM stores it: clamped to
// [0, 31.875] (NaN and -0 to 0, as Xenia's NClamp) and rounded to 7e3, from
// Xenia's PreClampedFloat32To7e3 / Float7e3To32.
float Round7e3(float value)
{
#if defined(NG2_NX_7E3_UNORM)
    // Single-sample RGBA8 only. The subnormal and first normal
    // intervals share the 1/512 step. Above 1/2 the step is 1/256
    // until the UNORM output saturates. Keep NaNs at positive zero.
    float x = select(value > 0.0, value, 0.0);
    return select(x < 0.5, round(x * 512.0) * (1.0 / 512.0),
                  saturate(round(x * 256.0) * (1.0 / 256.0)));
#elif defined(NG2_NX_FP16_7E3)
    // ResolveByDraw reads individual RGBA16F samples, never filtered
    // values. Positive float bits are ordered. 0x41ff0000 is 31.875.
    uint f = min(select(value > 0.0, asuint(value), 0u), 0x41ff0000u);
    float x = asfloat(f);
    // A normal 7e3 value needs just seven fraction bits. Round the
    // binary32 representation to nearest even, including exponent carries.
    uint normal = (f + 0x7fffu + ((f >> 16) & 1u)) & 0xffff0000u;
    // Below 1/4 the step is 1/512. For half inputs at or above the
    // first midpoint (2^-10) the reference shift discards only zeros.
    return select(x < 0.25, round(x * 512.0) * (1.0 / 512.0), asfloat(normal));
#else
    uint f = (value > 0.0) ? asuint(min(value, 31.875)) : 0u;
    uint denormal = ((f & 0x7FFFFFu) | 0x800000u) >> min(125u - (f >> 23), 24u);
    uint biased = f < 0x3E800000u ? denormal : f - (124u << 23);
    uint f10 = ((biased + 0x7FFFu + ((biased >> 16) & 1u)) >> 16) & 0x3FFu;
    uint exponent = f10 >> 7, mantissa = f10 & 0x7Fu;
    return exponent == 0 ? float(mantissa) / 512.0
                         : (1.0 + float(mantissa) / 128.0) * exp2(float(exponent) - 3.0);
#endif
}

// Color and 2-bit alpha of one 7e3 sample.
float4 Round7e3(float4 color)
{
    return float4(Round7e3(color.r), Round7e3(color.g), Round7e3(color.b),
                  round(saturate(color.a) * 3.0) / 3.0);
}
