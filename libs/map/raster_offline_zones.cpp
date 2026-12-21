#include "map/raster_offline_zones.hpp"

#include "map/raster_tile_provider.hpp"

#include "platform/platform.hpp"

#include "coding/file_writer.hpp"
#include "coding/internal/file_data.hpp"

#include "base/exception.hpp"
#include "base/logging.hpp"
#include "base/string_utils.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <system_error>

namespace
{
std::string_view constexpr kRegistryFile = "zones.tsv";
std::string_view constexpr kRegistryHeader = "# RasterOfflineZones v1";
size_t constexpr kFieldCount = 13;

// Mercator coordinates are stored as integers (1e-9 units, about 0.1 mm): exact, locale-independent.
double constexpr kCoordScale = 1e9;

int64_t ToFixed(double v)
{
  return std::llround(v * kCoordScale);
}

template <typename T>
bool ParseNumber(std::string_view s, T & value)
{
  auto const [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), value);
  return ec == std::errc() && ptr == s.data() + s.size();
}

// A line: id, source, minX, minY, maxX, maxY, minZoom, maxZoom, tiles, stored, bytes, time, name.
std::optional<RasterOfflineZones::Zone> ParseLine(std::string const & line)
{
  std::vector<std::string_view> fields;
  size_t start = 0;
  while (fields.size() + 1 < kFieldCount)
  {
    size_t const tab = line.find('\t', start);
    if (tab == std::string::npos)
      return {};
    fields.emplace_back(line.data() + start, tab - start);
    start = tab + 1;
  }
  fields.emplace_back(line.data() + start, line.size() - start);  // the name, last: it may hold anything else

  RasterOfflineZones::Zone zone;
  int64_t minX, minY, maxX, maxY;
  if (!ParseNumber(fields[0], zone.m_id) || zone.m_id == 0 || fields[1].empty() || !ParseNumber(fields[2], minX) ||
      !ParseNumber(fields[3], minY) || !ParseNumber(fields[4], maxX) || !ParseNumber(fields[5], maxY) ||
      !ParseNumber(fields[6], zone.m_minZoom) || !ParseNumber(fields[7], zone.m_maxZoom) ||
      !ParseNumber(fields[8], zone.m_tiles) || !ParseNumber(fields[9], zone.m_storedTiles) ||
      !ParseNumber(fields[10], zone.m_bytes) || !ParseNumber(fields[11], zone.m_time))
    return {};
  zone.m_sourceKey = std::string(fields[1]);
  zone.m_rect = m2::RectD(minX / kCoordScale, minY / kCoordScale, maxX / kCoordScale, maxY / kCoordScale);
  zone.m_name = std::string(fields[12]);
  return zone;
}
}  // namespace

RasterOfflineZones::RasterOfflineZones(std::string root) : m_root(std::move(root))
{
  std::lock_guard lock(m_mutex);
  LoadLocked();
}

std::string RasterOfflineZones::CleanName(std::string name)
{
  std::replace_if(name.begin(), name.end(), [](char c) { return c == '\t' || c == '\n' || c == '\r'; }, ' ');
  strings::Trim(name);
  return name;
}

void RasterOfflineZones::LoadLocked()
{
  m_zones.clear();
  std::ifstream in(m_root + std::string(kRegistryFile));
  std::string line;
  while (std::getline(in, line))
  {
    if (line.empty() || line.front() == '#')
      continue;
    if (auto zone = ParseLine(line))
    {
      m_nextId = std::max(m_nextId, zone->m_id + 1);
      m_zones.push_back(std::move(*zone));
    }
    else
    {
      LOG(LWARNING, ("Unreadable offline zone line skipped:", line));
    }
  }
}

bool RasterOfflineZones::SaveLocked() const
{
  if (!Platform::MkDirRecursively(m_root))
  {
    LOG(LWARNING, ("Cannot create the offline store", m_root));
    return false;
  }
  std::ostringstream out;
  out << kRegistryHeader << '\n';
  for (auto const & z : m_zones)
  {
    out << z.m_id << '\t' << z.m_sourceKey << '\t' << ToFixed(z.m_rect.minX()) << '\t' << ToFixed(z.m_rect.minY())
        << '\t' << ToFixed(z.m_rect.maxX()) << '\t' << ToFixed(z.m_rect.maxY()) << '\t' << z.m_minZoom << '\t'
        << z.m_maxZoom << '\t' << z.m_tiles << '\t' << z.m_storedTiles << '\t' << z.m_bytes << '\t' << z.m_time
        << '\t' << CleanName(z.m_name) << '\n';
  }
  std::string const text = out.str();

  // Temp file + rename: a crash while writing never leaves a truncated registry.
  std::string const path = m_root + std::string(kRegistryFile);
  std::string const tmp = path + ".tmp";
  try
  {
    {
      FileWriter writer(tmp);
      writer.Write(text.data(), text.size());
    }
    base::RenameFileX(tmp, path);
  }
  catch (RootException const & e)
  {
    LOG(LWARNING, ("Cannot save the offline zones", path, e.what()));
    base::DeleteFileX(tmp);
    return false;
  }
  return true;
}

std::vector<RasterOfflineZones::Zone> RasterOfflineZones::List() const
{
  std::lock_guard lock(m_mutex);
  return m_zones;
}

std::optional<RasterOfflineZones::Zone> RasterOfflineZones::Get(uint32_t id) const
{
  std::lock_guard lock(m_mutex);
  auto const it = std::find_if(m_zones.begin(), m_zones.end(), [id](Zone const & z) { return z.m_id == id; });
  if (it == m_zones.end())
    return {};
  return *it;
}

uint32_t RasterOfflineZones::Add(Zone zone)
{
  std::lock_guard lock(m_mutex);
  zone.m_id = m_nextId++;
  zone.m_name = CleanName(std::move(zone.m_name));
  m_zones.push_back(std::move(zone));
  if (!SaveLocked())
  {
    m_zones.pop_back();
    return 0;
  }
  return m_zones.back().m_id;
}

bool RasterOfflineZones::Update(Zone const & zone)
{
  std::lock_guard lock(m_mutex);
  auto const it = std::find_if(m_zones.begin(), m_zones.end(), [&zone](Zone const & z) { return z.m_id == zone.m_id; });
  if (it == m_zones.end())
    return false;
  *it = zone;
  it->m_name = CleanName(it->m_name);
  return SaveLocked();
}

std::optional<uint64_t> RasterOfflineZones::Remove(uint32_t id)
{
  // Drop the zone from the registry first (short lock), then delete the files without the lock:
  // a large zone has up to RasterTileProvider::kMaxPrefetchTiles files, and List() must stay fast.
  // The caller makes sure no download runs meanwhile (Framework::DeleteBackgroundTilesZone).
  Zone zone;
  std::vector<Zone> others;
  {
    std::lock_guard lock(m_mutex);
    auto const it = std::find_if(m_zones.begin(), m_zones.end(), [id](Zone const & z) { return z.m_id == id; });
    if (it == m_zones.end())
      return {};
    zone = *it;
    m_zones.erase(it);
    SaveLocked();
    for (auto const & z : m_zones)
      if (z.m_sourceKey == zone.m_sourceKey)
        others.push_back(z);
  }

  // Tiles that another zone of the same source still covers stay (neighbouring zones share the
  // tiles of the low zooms): the other zones' areas are tested per tile, no per-tile index needed.
  std::string const dir = GetSourceDir(zone.m_sourceKey);
  uint64_t freed = 0;
  for (auto const & tile : RasterTileProvider::ListPrefetchTiles(zone.m_rect, zone.m_minZoom, zone.m_maxZoom))
  {
    bool const shared = std::any_of(others.begin(), others.end(), [&tile](Zone const & z)
    { return RasterTileProvider::IsTileInArea(tile, z.m_rect, z.m_minZoom, z.m_maxZoom); });
    if (shared)
      continue;
    std::string const path = dir + tile.GetFileName();
    uint64_t size = 0;
    if (Platform::GetFileSizeByFullPath(path, size) && base::DeleteFileX(path))
      freed += size;
  }
  LOG(LINFO, ("Offline zone", zone.m_id, "removed,", freed / 1024, "KB freed"));
  return freed;
}

uint64_t RasterOfflineZones::ComputeStoreBytes() const
{
  namespace fs = std::filesystem;
  std::error_code ec;
  uint64_t total = 0;
  for (fs::recursive_directory_iterator it(m_root, ec), end; !ec && it != end; it.increment(ec))
  {
    if (it->is_regular_file(ec) && it->path().extension() == ".tile")
    {
      auto const size = it->file_size(ec);
      if (!ec)
        total += size;
      ec.clear();
    }
  }
  return total;
}

uint64_t RasterOfflineZones::GetFreeBytes() const
{
  namespace fs = std::filesystem;
  std::error_code ec;
  // Before the first download the store folder does not exist yet: ask its parent (writable dir).
  fs::path path(m_root);
  if (!fs::exists(path, ec))
    path = GetPlatform().WritableDir();
  auto const info = fs::space(path, ec);
  return ec ? 0 : static_cast<uint64_t>(info.available);
}
