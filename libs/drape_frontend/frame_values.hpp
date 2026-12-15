#pragma once

#include "shaders/program_params.hpp"

#include "base/assert.hpp"

#include <type_traits>
#include <utility>

namespace df
{
#define DECLARE_SETTER(name, field)                                                                \
  template <typename T>                                                                            \
  struct Check##name                                                                               \
  {                                                                                                \
  private:                                                                                         \
    static void Detect(...);                                                                       \
    template <typename U>                                                                          \
    static decltype(std::declval<U>().field) Detect(U const &);                                    \
                                                                                                   \
  public:                                                                                          \
    static constexpr bool Value = !std::is_same<void, decltype(Detect(std::declval<T>()))>::value; \
  };                                                                                               \
  template <typename ParamsType>                                                                   \
  std::enable_if_t<Check##name<ParamsType>::Value> name(ParamsType & params) const                 \
  {                                                                                                \
    params.field = field;                                                                          \
  }                                                                                                \
  template <typename ParamsType>                                                                   \
  std::enable_if_t<!Check##name<ParamsType>::Value> name(ParamsType & params) const                \
  {}

struct FrameValues
{
  glsl::mat4 m_projection{1.0f};
  glsl::mat4 m_pivotTransform{1.0f};
  float m_zScale = 1.0f;
  // The terrain hillshade light, see MapProgramParams::m_terrainLightDir.
  glsl::vec4 m_terrainLightDir = gpu::kDefaultTerrainLightDir;
  // 1 draws the slope angle bands over the terrain hillshade (the "Slopes" layer), 0 not.
  float m_slopeBands = 0.0f;

  template <typename ParamsType>
  void SetTo(ParamsType & params) const
  {
    SetProjection(params);
    SetPivotTransform(params);
    SetZScale(params);
    SetTerrainLightDir(params);
    SetSlopeBands(params);
  }

private:
  DECLARE_SETTER(SetProjection, m_projection)
  DECLARE_SETTER(SetPivotTransform, m_pivotTransform)
  DECLARE_SETTER(SetZScale, m_zScale)
  DECLARE_SETTER(SetTerrainLightDir, m_terrainLightDir)
  DECLARE_SETTER(SetSlopeBands, m_slopeBands)
};
}  // namespace df
