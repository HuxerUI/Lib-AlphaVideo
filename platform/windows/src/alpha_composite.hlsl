cbuffer AlphaParams : register(b0) {
  float4 rgb_uv;      // (x, y, width, height) in top-left normalized [0, 1]
  float4 rgb_clamp;   // (min_u, min_v, max_u, max_v) half-texel inset bounds
  float4 alpha_uv;    // (x, y, width, height) in top-left normalized [0, 1]
  float4 alpha_clamp; // (min_u, min_v, max_u, max_v) half-texel inset bounds
  float4 options;     // x: color_mode (0=Straight, 1=Premultiplied), y: alpha_cutoff, z/w: reserved
};

Texture2D src_tex : register(t0);
SamplerState linear_clamp : register(s0);

struct VSOut {
  float4 position : SV_POSITION;
  float2 uv : TEXCOORD0;
};

VSOut VSMain(uint vertex_id : SV_VertexID) {
  VSOut output;
  float2 uv = float2((vertex_id << 1) & 2, vertex_id & 2);
  output.uv = uv;
  output.position = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, 0.0, 1.0);
  return output;
}

float4 PSMain(VSOut input) : SV_TARGET {
  float2 uv = input.uv;
  float2 rgb_coord = clamp(rgb_uv.xy + uv * rgb_uv.zw, rgb_clamp.xy, rgb_clamp.zw);
  float2 alpha_coord = clamp(alpha_uv.xy + uv * alpha_uv.zw, alpha_clamp.xy, alpha_clamp.zw);

  float3 rgb = src_tex.Sample(linear_clamp, rgb_coord).rgb;
  float3 alpha_sample = src_tex.Sample(linear_clamp, alpha_coord).rgb;
  float a = saturate(dot(alpha_sample, float3(0.2126, 0.7152, 0.0722)));
  if (a <= options.y) {
    return float4(0.0, 0.0, 0.0, 0.0);
  }
  float3 out_rgb = (options.x > 0.5) ? min(rgb, float3(a, a, a)) : (rgb * a);
  return float4(out_rgb, a);
}
