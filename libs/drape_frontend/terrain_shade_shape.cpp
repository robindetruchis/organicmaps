#include "drape_frontend/terrain_shade_shape.hpp"

#include "drape_frontend/render_state_extension.hpp"
#include "drape_frontend/shape_view_params.hpp"

#include "shaders/programs.hpp"

#include "drape/attribute_provider.hpp"
#include "drape/batcher.hpp"

#include "terrain/terrain_normals.hpp"

#include "indexer/drawing_rule_def.hpp"

#include "coding/point_coding.hpp"

#include "geometry/clipping.hpp"
#include "geometry/mercator.hpp"
#include "geometry/robust_orientation.hpp"

#include <cmath>

namespace df
{
namespace
{
glsl::vec3 ToUnitNormal(terrain::TerrainNormal const & n)
{
  double const length = std::sqrt(n.m_x * n.m_x + n.m_y * n.m_y + n.m_z * n.m_z);
  return length < 1e-15 ? glsl::vec3(0, 0, 1) : glsl::vec3(n.m_x / length, n.m_y / length, n.m_z / length);
}

// The unit normal of ONE terrain triangle, not averaged with its neighbors: it carries the exact
// slope of the stored surface, so the slope bands are not flattened by the vertex smoothing.
// Same frame and formula as terrain::CalculateTerrainNormals: mercator x (east) and y (north),
// the altitude difference converted to mercator units by zScale, +z up.
glsl::vec3 FaceUnitNormal(m2::PointD const & a, m2::PointD const & b, m2::PointD const & c, double altitudeA,
                          double altitudeB, double altitudeC, double zScale)
{
  auto const ab = b - a, ac = c - a;
  double const dzb = (altitudeB - altitudeA) * zScale, dzc = (altitudeC - altitudeA) * zScale;
  terrain::TerrainNormal n;
  n.m_x = ab.y * dzc - dzb * ac.y;
  n.m_y = dzb * ac.x - ab.x * dzc;
  n.m_z = ab.x * ac.y - ab.y * ac.x;
  // The TIN and the raster triangles are both CCW, so z is already positive; flip anyway so the
  // normal always points up whatever the winding (the hillshade lighting relies on it).
  if (n.m_z < 0)
  {
    n.m_x = -n.m_x;
    n.m_y = -n.m_y;
    n.m_z = -n.m_z;
  }
  return ToUnitNormal(n);
}
}  // namespace

// Flat (per-triangle) shading: every emitted triangle gets the normal of its own face, both for
// the TIN and for the raster patches. The raster cells are emitted as a triangle list instead of
// the grid strips, because a strip shares its vertices (and so its normals) between triangles.
// Trade-off: the slope is not smoothed anymore, but the mesh facets show in the hillshade, and
// the raster parts cost about 1.5x more vertices than with the strips.
TerrainShadeGeometry BuildTerrainShade(terrain::TerrainData const & data, m2::RectD const & tileRect,
                                       base::SharedCancellable const & cancellable)
{
  auto const & mesh = data.m_mesh;

  // Mercator units per altitude meter at the tile latitude (the projection is conformal:
  // the x and y local scales are equal).
  m2::PointD const center = tileRect.Center();
  double const zScale = 1.0 / mercator::DistanceOnEarth({center.x - 0.5, center.y}, {center.x + 0.5, center.y});

  auto const & points = mesh.GetPoints();
  auto const & altitudes = mesh.GetAltitudes();
  auto const & triangles = mesh.GetTriangles();

  TerrainShadeGeometry geometry;
  auto & vertices = geometry.m_triangles;
  auto const makeVertex = [&](m2::PointD const & p, glsl::vec3 const & normal)
  {
    m2::PointD const local = MapShape::ConvertToLocal(p, center, kShapeCoordScalar);
    return gpu::TerrainShadeVertex(glsl::vec3(local.x, local.y, drule::kMinLayeredDepthFg), normal);
  };
  // Clips to the tile (the alpha layer must not double-blend across the tiles) and emits in
  // the CW drape winding (cf. ApplyAreaFeature); TWM triangles are CCW. The clip points
  // interpolate the vertex normals barycentrically (the shader renormalizes).
  auto const emitClipped = [&](m2::PointD const & pa, m2::PointD const & pb, m2::PointD const & pc,
                               glsl::vec3 const & na, glsl::vec3 const & nb, glsl::vec3 const & nc)
  {
    double const orientation = m2::robust::OrientedS(pa, pb, pc);
    double constexpr kEmptyTriangleS = kMwmPointAccuracy * kMwmPointAccuracy * 0.01;
    if (std::fabs(orientation) < kEmptyTriangleS)
      return;

    if (tileRect.IsPointInside(pa) && tileRect.IsPointInside(pb) && tileRect.IsPointInside(pc))
    {
      vertices.push_back(makeVertex(pa, na));
      vertices.push_back(orientation < 0 ? makeVertex(pb, nb) : makeVertex(pc, nc));
      vertices.push_back(orientation < 0 ? makeVertex(pc, nc) : makeVertex(pb, nb));
      return;
    }
    auto const emit = [&](m2::PointD const & ca, m2::PointD const & cb, m2::PointD const & cc)
    {
      for (auto const & p : {ca, cb, cc})
      {
        auto const fa = static_cast<float>(m2::CrossProduct(p - pc, pb - pc) / orientation);
        auto const fb = static_cast<float>(m2::CrossProduct(pa - pc, p - pc) / orientation);
        vertices.push_back(makeVertex(p, fa * na + fb * nb + (1.0f - fa - fb) * nc));
      }
    };
    if (orientation < 0)
      m2::ClipTriangleByRect(tileRect, pa, pb, pc, emit);
    else
      m2::ClipTriangleByRect(tileRect, pa, pc, pb, emit);
  };

  // TIN: one face normal per triangle, computed only for the triangles that reach the tile.
  for (size_t t = 0; t + 2 < triangles.size(); t += 3)
  {
    if ((t % 3072 == 0) && cancellable.IsCancelled())
      return {};
    uint32_t const i0 = triangles[t], i1 = triangles[t + 1], i2 = triangles[t + 2];
    m2::RectD triRect(points[i0], points[i1]);
    triRect.Add(points[i2]);
    if (!tileRect.IsIntersect(triRect))
      continue;
    auto const normal =
        FaceUnitNormal(points[i0], points[i1], points[i2], altitudes[i0], altitudes[i1], altitudes[i2], zScale);
    emitClipped(points[i0], points[i1], points[i2], normal, normal, normal);
  }

  // Raster patches: the two triangles of every cell (the RasterPatch::Triangle split, with the
  // fixed SW-NE diagonal), each with its own face normal. emitClipped keeps the cells inside the
  // tile as they are and clips the edge cells, so geometry.m_gridRows stays empty.
  for (auto const & patch : data.m_rasterPatches)
  {
    if (cancellable.IsCancelled())
      return {};
    if (!tileRect.IsIntersect(patch.GetRect()))
      continue;
    uint32_t const stride = patch.CellsX() + 1;
    for (uint32_t y = 0; y < patch.CellsY(); ++y)
    {
      if (cancellable.IsCancelled())
        return {};
      for (uint32_t x = 0; x < patch.CellsX(); ++x)
      {
        // Skip the cells that do not reach the tile (SW and NE corners bound the cell).
        uint32_t const sw = y * stride + x, ne = sw + stride + 1;
        if (!tileRect.IsIntersect(m2::RectD(patch.Point(sw), patch.Point(ne))))
          continue;
        for (uint32_t t : {2 * (y * patch.CellsX() + x), 2 * (y * patch.CellsX() + x) + 1})
        {
          auto const v = patch.Triangle(t);
          m2::PointD const a = patch.Point(v[0]), b = patch.Point(v[1]), c = patch.Point(v[2]);
          auto const normal =
              FaceUnitNormal(a, b, c, patch.m_heights[v[0]], patch.m_heights[v[1]], patch.m_heights[v[2]], zScale);
          emitClipped(a, b, c, normal, normal, normal);
        }
      }
    }
  }
  return geometry;
}

void TerrainShadeShape::Draw(ref_ptr<dp::GraphicsContext> context, ref_ptr<dp::Batcher> batcher,
                             ref_ptr<dp::TextureManager> /* textures */) const
{
  // The geometry layer with the default alpha blending, drawn after the area fills and the
  // solid-fill patterns but before the hatchings (see the Program enum). Lighting uses
  // vertex normals and the live light direction, so no color texture is needed.
  // Every tile shades at the same depth: Less blends one layer only where the tiles of two
  // zooms or generations overlap until the old ones are deleted.
  auto state = CreateRenderState(gpu::Program::TerrainShade, DepthLayer::GeometryLayer);
  state.SetDepthTestEnabled(true);
  state.SetDepthFunction(dp::TestFunction::Less);

  dp::AttributeProvider provider(1, static_cast<uint32_t>(m_vertices.size()));
  // The provider only reads the stream; ref_ptr is not const-aware.
  provider.InitStream(0, gpu::TerrainShadeVertex::GetBindingInfo(),
                      make_ref(const_cast<gpu::TerrainShadeVertex *>(m_vertices.data())));
  batcher->InsertTriangleList(context, state, make_ref(&provider));
}

void TerrainGridShadeShape::Draw(ref_ptr<dp::GraphicsContext> context, ref_ptr<dp::Batcher> batcher,
                                 ref_ptr<dp::TextureManager> /* textures */) const
{
  auto state = CreateRenderState(gpu::Program::TerrainShade, DepthLayer::GeometryLayer);
  state.SetDepthTestEnabled(true);
  state.SetDepthFunction(dp::TestFunction::Less);
  for (auto const & row : m_rows)
  {
    dp::AttributeProvider provider(1, static_cast<uint32_t>(row.size()));
    provider.InitStream(0, gpu::TerrainShadeVertex::GetBindingInfo(),
                        make_ref(const_cast<gpu::TerrainShadeVertex *>(row.data())));
    batcher->InsertTriangleStrip(context, state, make_ref(&provider), false /* canDivide */);
  }
}
}  // namespace df
