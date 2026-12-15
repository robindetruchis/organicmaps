layout (location = 0) in vec3 a_position;
layout (location = 1) in vec3 a_normal;

layout (location = 0) out float v_intensity;
// Cosine of the terrain slope angle at the vertex: 1.0 is flat ground, 0.0 is a vertical wall.
layout (location = 1) out float v_slopeCos;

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
  vec4 pos = vec4(a_position, 1) * u_modelView * u_projection;
  gl_Position = applyPivotTransform(pos, u_pivotTransform, 0.0);
  // The Lambert intensity relative to the flat ground under the CURRENT light (the
  // light z IS the flat intensity): the light moves per frame, the mesh normals do
  // not. The shadow half is gamma-lifted (u_terrainLightDir.w) so the gentle slopes
  // stay visible; see df::BuildTerrainShade for the mesh/normals side.
  vec3 unitNormal = normalize(a_normal);
  float intensity = dot(unitNormal, u_terrainLightDir.xyz);
  float flatIntensity = u_terrainLightDir.z;
  float rel = (intensity - flatIntensity) / (intensity < flatIntensity ? flatIntensity : 1.0 - flatIntensity);
  v_intensity = rel < 0.0 ? -pow(-rel, u_terrainLightDir.w) : rel;
  // Slope angle shading: df::BuildTerrainShade builds the normals with the altitude converted
  // to Mercator units at the tile latitude (conformal projection, no vertical exaggeration),
  // so the vertical component of the unit normal is exactly cos(slope angle).
  v_slopeCos = abs(unitNormal.z);
}
