layout (location = 0) in float v_intensity;
// Cosine of the slope angle, interpolated from the vertices (see terrain_shade.vsh.glsl).
layout (location = 1) in float v_slopeCos;

layout (location = 0) out vec4 v_FragColor;

layout (binding = 0) uniform UBO
{
  mat4 u_modelView;
  mat4 u_projection;
  mat4 u_pivotTransform;
  vec2 u_contrastGamma;
  float u_opacity;
  float u_zScale;
  float u_isOutlinePass;
  // MapProgramParams::m_bookmarkScale, unused here.
  float u_dummy1;
  // 1.0 draws the slope angle bands (the "Slopes" layer), 0.0 only the hillshade.
  // Same offset as MapProgramParams::m_slopeBands (the Vulkan UBO is a copy of the C++ struct).
  float u_slopeBands;
  float u_dummy3;
  vec4 u_terrainLightDir;
};

void main()
{
  // The interpolated intensity is relative to the flat ground: negative - the slope faces
  // away from the light (black shadow), positive - towards it (white highlight).
  // Shadows are capped at 96/255 opacity for relief contrast; highlights at 40/255
  // keep the underlying map colors legible.
  const float kShadowMaxAlpha = 0.376;
  const float kHighlightMaxAlpha = 0.157;
  float shadow = clamp(-v_intensity, 0.0, 1.0);
  float highlight = clamp(v_intensity, 0.0, 1.0);
  LOW_P vec4 color = vec4(vec3(step(0.0, v_intensity)), shadow * kShadowMaxAlpha + highlight * kHighlightMaxAlpha);

  // Slope angle bands. The bands are compared on the cosine, which decreases as the slope
  // steepens, so no acos() is needed per pixel. Below 25 degrees the plain hillshade stays.
  const float kCos25 = 0.906308;
  const float kCos30 = 0.866025;
  const float kCos35 = 0.819152;
  const float kCos40 = 0.766044;
  const float kCos45 = 0.707107;
  // Band colors (RGB, 0..1). Tune them here.
  const vec3 kColor25to30 = vec3(0.70, 0.70, 0.70);  // 25-30 deg: light grey
  const vec3 kColor30to35 = vec3(1.00, 0.88, 0.00);  // 30-35 deg: yellow
  const vec3 kColor35to40 = vec3(1.00, 0.55, 0.00);  // 35-40 deg: orange
  const vec3 kColor40to45 = vec3(0.90, 0.00, 0.00);  // 40-45 deg: red
  const vec3 kColor45plus = vec3(0.55, 0.00, 0.75);  // >= 45 deg: purple
  // Band opacity over the map: higher hides more of the trails and labels under the color.
  const float kBandAlpha = 0.45;
  // How much the hillshade shadow darkens a band, so the relief stays readable in color.
  const float kBandShadowDarkening = 0.35;

  // The bands are drawn only when the "Slopes" layer is on (u_slopeBands, see df::FrameValues).
  if (u_slopeBands > 0.5 && v_slopeCos <= kCos25)
  {
    vec3 band;
    if (v_slopeCos > kCos30)
      band = kColor25to30;
    else if (v_slopeCos > kCos35)
      band = kColor30to35;
    else if (v_slopeCos > kCos40)
      band = kColor35to40;
    else if (v_slopeCos > kCos45)
      band = kColor40to45;
    else
      band = kColor45plus;
    color = vec4(band * (1.0 - shadow * kBandShadowDarkening), kBandAlpha);
  }

  color.a *= u_opacity;
  v_FragColor = color;
}
