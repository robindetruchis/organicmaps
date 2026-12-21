#include "map/raster_tile_provider.hpp"

#include "platform/http_client.hpp"
#include "platform/platform.hpp"

#include "coding/file_writer.hpp"
#include "coding/internal/file_data.hpp"

#include "geometry/mercator.hpp"

#include "base/assert.hpp"
#include "base/exception.hpp"
#include "base/logging.hpp"

#include "3party/stb_image/stb_image.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <future>
#include <memory>
#include <string_view>
#include <tuple>
#include <vector>

namespace
{
double constexpr kRequestTimeoutSec = 10.0;

// Prefetch: parallel downloads (a few, to stay polite with the tile server), how often a waiting
// worker checks the cancel flag, and a safety deadline on top of the transport timeout.
size_t constexpr kPrefetchThreads = 4;
auto constexpr kPrefetchPollPeriod = std::chrono::milliseconds(100);
auto constexpr kPrefetchRequestDeadline = std::chrono::seconds(static_cast<int>(kRequestTimeoutSec) + 5);

// Inclusive XYZ index range of the web-mercator tiles of zoom z that intersect a mercator rect.
struct TileRange
{
  int m_minX, m_maxX, m_minY, m_maxY;
  uint64_t Count() const { return static_cast<uint64_t>(m_maxX - m_minX + 1) * (m_maxY - m_minY + 1); }
};

TileRange GetTileRange(m2::RectD const & rect, int z)
{
  int const n = 1 << z;
  // OM mercator spans [-180, 180] on both axes. XYZ x grows east from the west edge; XYZ y grows
  // south from the north edge (same convention as ToSourceTile).
  auto const toIndex = [n](double fraction)
  { return std::clamp(static_cast<int>(std::floor(fraction * n)), 0, n - 1); };
  using mercator::Bounds;
  return {toIndex((rect.minX() - Bounds::kMinX) / Bounds::kRangeX),
          toIndex((rect.maxX() - Bounds::kMinX) / Bounds::kRangeX),
          toIndex((Bounds::kMaxY - rect.maxY()) / Bounds::kRangeY),
          toIndex((Bounds::kMaxY - rect.minY()) / Bounds::kRangeY)};
}

// Free space on the volume of dir (or of its parent when it does not exist yet), 0 if unknown.
uint64_t FreeBytes(std::string const & dir)
{
  namespace fs = std::filesystem;
  std::error_code ec;
  fs::path path(dir);
  while (!path.empty() && !fs::exists(path, ec))
    path = path.parent_path();
  auto const info = fs::space(path.empty() ? fs::path(".") : path, ec);
  return ec ? 0 : static_cast<uint64_t>(info.available);
}

// XYZ raster PNGs store row 0 = north (image top). The tile-background shader maps the quad's
// south edge (mercator minY) to texture v = 0, and a sampler's v = 0 returns the first uploaded
// row on both GL and Metal. So we reverse rows here to make uploaded row 0 == tile south edge.
bool constexpr kFlipVertically = true;

std::string SubstituteZXY(std::string tmpl, int z, int x, int y)
{
  auto const replace = [&tmpl](std::string_view from, int value)
  {
    auto const pos = tmpl.find(from);
    if (pos != std::string::npos)
      tmpl.replace(pos, from.size(), std::to_string(value));
  };
  replace("{z}", z);
  replace("{x}", x);
  replace("{y}", y);
  return tmpl;
}

df::TileKey CoordinateKey(df::TileKey const & key)
{
  return {key.m_x, key.m_y, key.m_zoomLevel};
}

// Packs an stb-decoded (top-first) RGBA buffer into a tightly-packed buffer, reversing rows when
// kFlipVertically so uploaded row 0 == the tile's south edge. Takes ownership of and frees `data`.
bool FlipAndPack(stbi_uc * data, int w, int h, std::vector<uint8_t> & rgba, uint32_t & width, uint32_t & height)
{
  if (data == nullptr || w <= 0 || h <= 0)
  {
    if (data != nullptr)
      stbi_image_free(data);
    return false;
  }

  width = static_cast<uint32_t>(w);
  height = static_cast<uint32_t>(h);
  size_t const rowBytes = static_cast<size_t>(w) * 4;
  rgba.resize(rowBytes * static_cast<size_t>(h));
  for (int row = 0; row < h; ++row)
  {
    int const srcRow = kFlipVertically ? (h - 1 - row) : row;
    std::copy_n(data + static_cast<size_t>(srcRow) * rowBytes, rowBytes,
                rgba.data() + static_cast<size_t>(row) * rowBytes);
  }
  stbi_image_free(data);
  return true;
}

// Cache-hit path: decode a cached tile (PNG/JPEG) straight from disk (false if absent/unreadable).
bool DecodeFileToRGBA(std::string const & path, std::vector<uint8_t> & rgba, uint32_t & width, uint32_t & height)
{
  int w = 0, h = 0, comp = 0;
  stbi_uc * data = stbi_load(path.c_str(), &w, &h, &comp, 4 /* desired RGBA channels */);
  return FlipAndPack(data, w, h, rgba, width, height);
}

// Freshly-downloaded path: decode encoded PNG/JPEG bytes held in memory.
bool DecodeMemoryToRGBA(char const * bytes, size_t size, std::vector<uint8_t> & rgba, uint32_t & width,
                        uint32_t & height)
{
  int w = 0, h = 0, comp = 0;
  stbi_uc * data =
      stbi_load_from_memory(reinterpret_cast<stbi_uc const *>(bytes), static_cast<int>(size), &w, &h, &comp, 4);
  return FlipAndPack(data, w, h, rgba, width, height);
}

// Best-effort write of the raw encoded tile (PNG/JPEG) to the disk cache (temp + atomic rename).
// Returns true if the file is now in place.
bool WriteTileCache(std::string const & cachePath, char const * bytes, size_t size)
{
  static std::atomic<uint64_t> counter{0};
  std::string const tmp = cachePath + ".tmp" + std::to_string(counter.fetch_add(1));
  try
  {
    {
      FileWriter writer(tmp);
      writer.Write(bytes, size);
    }
    base::RenameFileX(tmp, cachePath);
  }
  catch (RootException const & e)
  {
    LOG(LWARNING, ("Cache write failed", cachePath, e.what()));
    base::DeleteFileX(tmp);
    return false;
  }
  return true;
}
}  // namespace

RasterTileProvider::RasterTileProvider(Params params, TReadyFn onReady, TDownloadFn downloadFn)
  : m_params(std::move(params))
  , m_onReady(std::move(onReady))
  , m_downloadFn(std::move(downloadFn))
  , m_maxZoom(m_params.m_maxZoom)
{
  CHECK(m_onReady != nullptr, ());

  m_cacheDir = GetPlatform().WritableDir() + m_params.m_cacheSubdir + "/";
  if (!Platform::MkDirRecursively(m_cacheDir))
    LOG(LWARNING, ("Failed to create cache dir", m_cacheDir));
  // Created by the first prefetch only: browsing never writes there.
  m_offlineRoot = GetPlatform().WritableDir() + m_params.m_offlineSubdir + "/";
  m_offlineDir = m_offlineRoot + SourceKey(m_params.m_urlTemplate) + "/";

  LogConfig(m_params.m_urlTemplate, m_params.m_maxCacheBytes);

  // The scan stats every cached file — run it on the File thread instead of stalling the caller.
  // RequestTile's cache reads are posted to the same (serial) File queue, so they run after it.
  GetPlatform().RunTask(Platform::Thread::File, [this]() { InitDiskCache(); });
}

RasterTileProvider::~RasterTileProvider()
{
  CancelPrefetch();
  JoinPrefetch();
}

std::string RasterTileProvider::SourceKey(std::string const & urlTemplate)
{
  uint64_t hash = 14695981039346656037ull;  // FNV-1a 64-bit offset basis
  for (unsigned char const c : urlTemplate)
  {
    hash ^= c;
    hash *= 1099511628211ull;  // FNV prime
  }
  char hex[17];
  std::snprintf(hex, sizeof(hex), "%016llx", static_cast<unsigned long long>(hash));
  return hex;
}

std::string RasterTileProvider::GetOfflineDir() const
{
  std::lock_guard lock(m_activeMutex);
  return m_offlineDir;
}

std::string RasterTileProvider::SourceTile::GetUid() const
{
  return std::to_string(m_z) + "/" + std::to_string(m_x) + "/" + std::to_string(m_y);
}

std::string RasterTileProvider::SourceTile::GetFileName() const
{
  // Format-neutral extension: the bytes may be PNG or JPEG depending on the endpoint, and stb_image
  // sniffs the actual content on decode.
  return std::to_string(m_z) + "_" + std::to_string(m_x) + "_" + std::to_string(m_y) + ".tile";
}

RasterTileProvider::SourceTile RasterTileProvider::ToSourceTile(df::TileKey const & tileKey, int minZoom, int maxZoom)
{
  SourceTile src;

  // OM splits the world into 2^(Z-1) tiles per axis at zoomLevel Z (the "-1" is scales::INITIAL_LEVEL,
  // see scales.cpp), so the 0-based web-mercator zoom is Z-1.
  int const z = static_cast<int>(tileKey.m_zoomLevel) - 1;
  if (z < 1 || z < minZoom)
    return src;  // degenerate or below the configured minimum zoom

  int const n = 1 << z;
  // OM tile (0,0) corner sits at mercator (0,0) == lon 0 / lat 0; X grows east, Y grows north.
  // XYZ origin is the NW world corner with Y growing south, so shift X by a half-world and flip Y.
  int const webX = ((tileKey.m_x + n / 2) % n + n) % n;  // wrap antimeridian copies into [0, n)
  int const webY = n / 2 - 1 - tileKey.m_y;
  if (webY < 0 || webY >= n)
    return src;  // outside the vertical world extent

  src.m_z = z;
  src.m_x = webX;
  src.m_y = webY;

  // Over-zoom: the server has no tiles deeper than maxZoom, so sample a sub-rect of the
  // ancestor tile at maxZoom. Many child OM tiles then share one downloaded image (deduped by uid).
  if (z > maxZoom)
  {
    int const k = z - maxZoom;
    int const f = 1 << k;
    int const subX = webX & (f - 1);
    int const subY = webY & (f - 1);  // subY == 0 is the northern-most child
    src.m_z = maxZoom;
    src.m_x = webX >> k;
    src.m_y = webY >> k;
    float const inv = 1.0f / static_cast<float>(f);
    // Rows are flipped to south-first, so v grows north; subY == 0 (north) maps to the high-v band.
    src.m_rect = m2::RectF(static_cast<float>(subX) * inv, 1.0f - static_cast<float>(subY + 1) * inv,
                           static_cast<float>(subX + 1) * inv, 1.0f - static_cast<float>(subY) * inv);
  }

  return src;
}

bool RasterTileProvider::RequestTile(df::TileKey const & tileKey, dp::BackgroundMode mode)
{
  SourceTile const src = ToSourceTile(tileKey, m_params.m_minZoom, m_maxZoom.load());
  if (!src.IsValid())
    return false;

  // Skip tiles that don't intersect the configured coverage box. Use the wrapped rect: extended
  // world copies past the antimeridian have lon outside [-180, 180] and would fail the box test
  // otherwise, although ToSourceTile maps them onto valid source tiles.
  // Unclipped: background tiles use the real zoom (vector data clamps at GetUpperScale(), which would
  // misplace the lat/lon box test above that zoom).
  m2::RectD const ll = mercator::ToLatLon(tileKey.GetWrappedDataRect(false /* clipByDataMaxZoom */));
  if (ll.maxX() < m_params.m_minLon || ll.minX() > m_params.m_maxLon || ll.maxY() < m_params.m_minLat ||
      ll.minY() > m_params.m_maxLat)
    return false;

  std::string urlTemplate;
  std::string offlineDir;
  uint64_t requestId = 0;
  TCancelFn supersededCancel;
  {
    std::lock_guard lock(m_activeMutex);
    urlTemplate = m_params.m_urlTemplate;  // may be changed live by Reconfigure
    offlineDir = m_offlineDir;
    if (urlTemplate.empty())
      return false;  // not configured

    auto const activeKey = CoordinateKey(tileKey);
    auto const activeIt = m_active.find(activeKey);
    if (activeIt != m_active.end())
    {
      if (activeIt->second.m_clientGeneration == tileKey.m_generation)
        return true;  // this exact request is already in flight
      supersededCancel = std::move(activeIt->second.m_cancelFn);
      m_active.erase(activeIt);
    }

    requestId = ++m_nextRequestId;
    m_active.emplace(activeKey, ActiveRequest{requestId, tileKey.m_generation, {}});
  }
  if (supersededCancel)
    supersededCancel();

  std::string const url = SubstituteZXY(std::move(urlTemplate), src.m_z, src.m_x, src.m_y);

  // Read/decode the cache on the serial File queue; downloads are asynchronous on a miss.
  // Return true only if posted, so the renderer never awaits a request that cannot complete.
  auto const posted =
      GetPlatform().RunTask(Platform::Thread::File, [this, tileKey, mode, url, src, requestId, offlineDir]()
  {
    if (!IsActive(tileKey, requestId))
      return;

    std::vector<uint8_t> rgba;
    uint32_t width = 0, height = 0;
    auto const fileName = src.GetFileName();
    // Downloaded areas first: they are never evicted, so no LRU bookkeeping either.
    if (DecodeFileToRGBA(offlineDir + fileName, rgba, width, height))
    {
      if (DropActive(tileKey, requestId))
        m_onReady(tileKey, mode, src.GetUid(), width, height, src.m_rect, std::move(rgba));
      return;
    }
    if (DecodeFileToRGBA(m_cacheDir + fileName, rgba, width, height))  // cache hit
    {
      TouchCacheEntry(fileName);
      if (DropActive(tileKey, requestId))
        m_onReady(tileKey, mode, src.GetUid(), width, height, src.m_rect, std::move(rgba));
      return;
    }

    // Cache miss (file absent or unreadable): start the async download.
    StartDownload(tileKey, mode, url, src, requestId);
  });

  if (!posted.m_isSuccess)
  {
    DropActive(tileKey, requestId);
    return false;
  }

  return true;
}

void RasterTileProvider::StartDownload(df::TileKey const & tileKey, dp::BackgroundMode mode, std::string const & url,
                                       SourceTile const & src, uint64_t requestId)
{
  platform::HttpClient::CompletionHandler handler =
      [this, tileKey, mode, src, requestId](platform::HttpClient::Result result)
  {
    if (!result.m_success || result.m_errorCode != 200)
    {
      if (!DropActive(tileKey, requestId))
        return;
      LOG(LWARNING, ("Failed to download", src.GetUid(), "code", result.m_errorCode));
      // An empty uid reports a failed read to the renderer.
      m_onReady(tileKey, mode, {} /* imageUid */, 0, 0, {}, {});
      return;
    }

    auto const & body = result.m_serverResponse;
    std::vector<uint8_t> rgba;
    uint32_t width = 0, height = 0;
    if (body.empty() || !DecodeMemoryToRGBA(body.data(), body.size(), rgba, width, height))
    {
      if (!DropActive(tileKey, requestId))
        return;
      LOG(LWARNING, ("Failed to decode", src.GetUid()));
      // Same terminal-failure report as the download path above.
      m_onReady(tileKey, mode, {} /* imageUid */, 0, 0, {}, {});
      return;
    }

    auto const fileName = src.GetFileName();
    if (WriteTileCache(m_cacheDir + fileName, body.data(), body.size()))
      AddCacheEntry(fileName, body.size());

    // Deliver only if the request was not cancelled while it was in flight.
    if (DropActive(tileKey, requestId))
      m_onReady(tileKey, mode, src.GetUid(), width, height, src.m_rect, std::move(rgba));
  };

  AttachCancel(tileKey, requestId, StartTransfer(url, std::move(handler)));
}

RasterTileProvider::TCancelFn RasterTileProvider::StartTransfer(std::string const & url,
                                                                platform::HttpClient::CompletionHandler handler)
{
  if (m_downloadFn)
    return m_downloadFn(url, std::move(handler));

  platform::HttpClient request(url);
  request.SetTimeout(kRequestTimeoutSec);
  request.SetFollowRedirects(true);
  auto handle = request.RunHttpRequestAsync(std::move(handler));
  return [handle = std::move(handle)]() mutable { handle.Cancel(); };
}

void RasterTileProvider::CancelTile(df::TileKey const & tileKey, dp::BackgroundMode /* mode */)
{
  TCancelFn cancelFn;
  {
    std::lock_guard lock(m_activeMutex);
    auto const it = m_active.find(CoordinateKey(tileKey));
    if (it == m_active.end() || it->second.m_clientGeneration != tileKey.m_generation)
      return;
    cancelFn = std::move(it->second.m_cancelFn);
    m_active.erase(it);
  }
  if (cancelFn)
    cancelFn();
}

void RasterTileProvider::InitDiskCache()
{
  struct ScannedFile
  {
    time_t m_time;
    std::string m_name;
    uint64_t m_size;
  };

  // GetFilesByRegExp returns base names, which are exactly the cache index keys.
  Platform::FilesList names;
  Platform::GetFilesByRegExp(m_cacheDir, ".*\\.tile$", names);

  std::vector<ScannedFile> files;
  files.reserve(names.size());
  for (auto & name : names)
  {
    std::string const fullPath = m_cacheDir + name;
    uint64_t size = 0;
    if (!Platform::GetFileSizeByFullPath(fullPath, size))
      continue;
    files.push_back({Platform::GetFileCreationTime(fullPath), std::move(name), size});
  }

  // Oldest first, so least-recently-modified files sit at the front (LRU end) of the list.
  std::sort(files.begin(), files.end(),
            [](ScannedFile const & a, ScannedFile const & b) { return a.m_time < b.m_time; });

  std::lock_guard lock(m_cacheMutex);
  // Downloads are started only from later tasks on the same (single-threaded) File queue, so
  // nothing can index a tile before this scan finishes.
  ASSERT(m_cacheIndex.empty(), ());
  for (auto & f : files)
  {
    m_lru.push_back(f.m_name);
    m_cacheIndex.emplace(std::move(f.m_name), CacheEntry{f.m_size, std::prev(m_lru.end())});
    m_cacheBytes += f.m_size;
  }
  EvictDiskCacheLocked();  // in case the cap was lowered between runs

  LOG(LINFO, ("Disk cache", m_cacheIndex.size(), "tiles,", m_cacheBytes / 1024, "KB (cap",
              m_params.m_maxCacheBytes / 1024, "KB)"));
  m_cacheReady = true;  // a waiting prefetch may now index its own files
}

void RasterTileProvider::TouchCacheEntry(std::string const & name)
{
  std::lock_guard lock(m_cacheMutex);
  auto const it = m_cacheIndex.find(name);
  if (it == m_cacheIndex.end())
    return;
  // Move the node to the back (most-recently-used). Splice keeps the stored iterator valid.
  m_lru.splice(m_lru.end(), m_lru, it->second.m_lruIt);
}

void RasterTileProvider::AddCacheEntry(std::string const & name, uint64_t size)
{
  std::lock_guard lock(m_cacheMutex);
  auto const it = m_cacheIndex.find(name);
  if (it != m_cacheIndex.end())
  {
    // Overwritten (re-download): adjust the accounted size and promote to most-recently-used.
    m_cacheBytes -= it->second.m_size;
    it->second.m_size = size;
    m_cacheBytes += size;
    m_lru.splice(m_lru.end(), m_lru, it->second.m_lruIt);
  }
  else
  {
    m_lru.push_back(name);
    m_cacheIndex.emplace(name, CacheEntry{size, std::prev(m_lru.end())});
    m_cacheBytes += size;
  }
  EvictDiskCacheLocked();
}

void RasterTileProvider::EvictDiskCacheLocked()
{
  while (m_cacheBytes > m_params.m_maxCacheBytes && !m_lru.empty())
  {
    std::string const victim = std::move(m_lru.front());
    m_lru.pop_front();

    auto const it = m_cacheIndex.find(victim);
    if (it != m_cacheIndex.end())
    {
      m_cacheBytes -= std::min(m_cacheBytes, it->second.m_size);
      m_cacheIndex.erase(it);
    }

    if (!base::DeleteFileX(m_cacheDir + victim))
      LOG(LWARNING, ("Failed to evict cache file", victim));
  }
}

void RasterTileProvider::ClearDiskCacheLocked()
{
  for (auto const & name : m_lru)
    base::DeleteFileX(m_cacheDir + name);
  m_lru.clear();
  m_cacheIndex.clear();
  m_cacheBytes = 0;
}

void RasterTileProvider::LogConfig(std::string const & urlTemplate, uint64_t maxCacheBytes)
{
  LOG(LINFO, ("URL =", urlTemplate.substr(0, urlTemplate.find('?')), "; cache size =", maxCacheBytes / 1024, "KB"));
}

void RasterTileProvider::Reconfigure(std::string urlTemplate, uint64_t maxCacheBytes)
{
  LogConfig(urlTemplate, maxCacheBytes);

  bool urlChanged = false;
  {
    std::lock_guard lock(m_activeMutex);  // guards m_params.m_urlTemplate (also read in RequestTile)
    urlChanged = urlTemplate != m_params.m_urlTemplate;
    m_offlineDir = m_offlineRoot + SourceKey(urlTemplate) + "/";
    m_params.m_urlTemplate = std::move(urlTemplate);
  }

  // A prefetch of the old source must be fully stopped before the cache is cleared, otherwise it
  // could still move a cached tile of the new source into the old source's offline folder. No lock
  // is held here: the workers take m_cacheMutex.
  if (urlChanged)
  {
    CancelPrefetch();
    JoinPrefetch();
  }

  std::lock_guard lock(m_cacheMutex);
  m_params.m_maxCacheBytes = maxCacheBytes;

  // A different source reuses the same z/x/y file names for different imagery, so drop the cache
  // (the offline store is per source and stays). Same source with a smaller cap just needs eviction
  // down to the new limit.
  if (urlChanged)
    ClearDiskCacheLocked();
  else
    EvictDiskCacheLocked();
}

bool RasterTileProvider::IsActive(df::TileKey const & tileKey, uint64_t requestId) const
{
  std::lock_guard lock(m_activeMutex);
  auto const it = m_active.find(CoordinateKey(tileKey));
  return it != m_active.end() && it->second.m_id == requestId;
}

bool RasterTileProvider::DropActive(df::TileKey const & tileKey, uint64_t requestId)
{
  std::lock_guard lock(m_activeMutex);
  auto const it = m_active.find(CoordinateKey(tileKey));
  if (it == m_active.end() || it->second.m_id != requestId)
    return false;
  m_active.erase(it);
  return true;
}

void RasterTileProvider::AttachCancel(df::TileKey const & tileKey, uint64_t requestId, TCancelFn cancelFn)
{
  bool cancelImmediately = false;
  {
    std::lock_guard lock(m_activeMutex);
    auto const it = m_active.find(CoordinateKey(tileKey));
    if (it == m_active.end() || it->second.m_id != requestId)
      cancelImmediately = true;
    else
      it->second.m_cancelFn = std::move(cancelFn);
  }
  if (cancelImmediately && cancelFn)
    cancelFn();
}

void RasterTileProvider::SetMaxZoom(int maxZoom)
{
  m_maxZoom = maxZoom;
}

// ---- Offline prefetch ----

uint64_t RasterTileProvider::CountPrefetchTiles(m2::RectD const & mercatorRect, int minZoom, int maxZoom)
{
  uint64_t count = 0;
  for (int z = std::max(minZoom, 0); z <= maxZoom; ++z)
    count += GetTileRange(mercatorRect, z).Count();
  return count;
}

std::vector<RasterTileProvider::SourceTile> RasterTileProvider::ListPrefetchTiles(m2::RectD const & mercatorRect,
                                                                                  int minZoom, int maxZoom)
{
  std::vector<SourceTile> tiles;
  tiles.reserve(static_cast<size_t>(CountPrefetchTiles(mercatorRect, minZoom, maxZoom)));
  for (int z = std::max(minZoom, 0); z <= maxZoom; ++z)
  {
    auto const range = GetTileRange(mercatorRect, z);
    for (int y = range.m_minY; y <= range.m_maxY; ++y)
    {
      for (int x = range.m_minX; x <= range.m_maxX; ++x)
      {
        SourceTile tile;
        tile.m_z = z;
        tile.m_x = x;
        tile.m_y = y;
        tiles.push_back(tile);
      }
    }
  }
  return tiles;
}

bool RasterTileProvider::IsTileInArea(SourceTile const & tile, m2::RectD const & mercatorRect, int minZoom,
                                      int maxZoom)
{
  if (tile.m_z < std::max(minZoom, 0) || tile.m_z > maxZoom)
    return false;
  auto const range = GetTileRange(mercatorRect, tile.m_z);
  return tile.m_x >= range.m_minX && tile.m_x <= range.m_maxX && tile.m_y >= range.m_minY && tile.m_y <= range.m_maxY;
}

std::pair<int, int> RasterTileProvider::GetPrefetchZooms(int minZoom, int maxZoom) const
{
  // Same zoom range as the renderer requests: ToSourceTile never asks below zoom 1 or m_minZoom,
  // nor above the current maximum zoom.
  return {std::max({minZoom, m_params.m_minZoom, 1}), std::min(maxZoom, m_maxZoom.load())};
}

bool RasterTileProvider::StartPrefetch(m2::RectD const & mercatorRect, int minZoom, int maxZoom, bool overwrite,
                                       TPrefetchDoneFn onDone)
{
  std::lock_guard lock(m_prefetchMutex);
  if (static_cast<PrefetchState>(m_prefetchState.load()) == PrefetchState::Running)
    return false;

  PrefetchJob job;
  {
    std::lock_guard activeLock(m_activeMutex);
    job.m_urlTemplate = m_params.m_urlTemplate;
    job.m_offlineDir = m_offlineDir;
  }
  if (job.m_urlTemplate.empty())
    return false;

  std::tie(minZoom, maxZoom) = GetPrefetchZooms(minZoom, maxZoom);
  if (minZoom > maxZoom)
    return false;
  uint64_t const count = CountPrefetchTiles(mercatorRect, minZoom, maxZoom);
  if (count == 0 || count > kMaxPrefetchTiles)
    return false;
  if (!Platform::MkDirRecursively(job.m_offlineDir))
  {
    LOG(LWARNING, ("Cannot create the offline store", job.m_offlineDir));
    return false;
  }
  job.m_tiles = ListPrefetchTiles(mercatorRect, minZoom, maxZoom);
  job.m_overwrite = overwrite;
  job.m_onDone = std::move(onDone);
  job.m_result.m_sourceKey = SourceKey(job.m_urlTemplate);
  job.m_result.m_minZoom = minZoom;
  job.m_result.m_maxZoom = maxZoom;
  job.m_result.m_tiles = count;

  // A previous run has ended (its state is not Running): reap its thread before starting a new one.
  if (m_prefetchThread.joinable())
    m_prefetchThread.join();

  m_prefetchCancel = false;
  m_prefetchTotal = static_cast<uint32_t>(count);
  m_prefetchDone = 0;
  m_prefetchFailed = 0;
  m_prefetchBytes = 0;
  m_prefetchState = static_cast<uint8_t>(PrefetchState::Running);
  LOG(LINFO, ("Prefetch of", count, "tiles, zooms", minZoom, "to", maxZoom, overwrite ? "(update)" : ""));

  m_prefetchThread = std::thread([this, job = std::move(job)]() mutable { RunPrefetch(std::move(job)); });
  return true;
}

void RasterTileProvider::CancelPrefetch()
{
  m_prefetchCancel = true;
}

void RasterTileProvider::JoinPrefetch()
{
  std::lock_guard lock(m_prefetchMutex);
  if (m_prefetchThread.joinable())
    m_prefetchThread.join();
}

RasterTileProvider::PrefetchProgress RasterTileProvider::GetPrefetchProgress() const
{
  PrefetchProgress progress;
  progress.m_state = static_cast<PrefetchState>(m_prefetchState.load());
  progress.m_total = m_prefetchTotal;
  progress.m_done = m_prefetchDone;
  progress.m_failed = m_prefetchFailed;
  progress.m_bytes = m_prefetchBytes;
  return progress;
}

void RasterTileProvider::RunPrefetch(PrefetchJob job)
{
  // Wait for InitDiskCache (queued on the File thread at construction) to index the existing files.
  while (!m_cacheReady && !m_prefetchCancel)
    std::this_thread::sleep_for(kPrefetchPollPeriod);

  std::atomic<size_t> next{0};
  std::atomic<bool> storageFull{false};
  // Each worker takes the next tile index until the list is done, the storage is full or a cancel.
  auto const worker = [&]()
  {
    while (!m_prefetchCancel && !storageFull)
    {
      size_t const i = next++;
      if (i >= job.m_tiles.size())
        return;
      uint64_t bytes = 0;
      switch (PrefetchOne(job.m_tiles[i], job, bytes))
      {
      case FetchResult::Stored: m_prefetchBytes += bytes; break;
      case FetchResult::AlreadyStored: break;
      case FetchResult::Failed: ++m_prefetchFailed; break;
      case FetchResult::StorageFull: storageFull = true; return;
      case FetchResult::Cancelled: return;
      }
      ++m_prefetchDone;
    }
  };

  std::vector<std::thread> workers;
  for (size_t i = 0; i < std::min(kPrefetchThreads, job.m_tiles.size()); ++i)
    workers.emplace_back(worker);
  for (auto & w : workers)
    w.join();

  auto const state = m_prefetchCancel ? PrefetchState::Cancelled
                     : storageFull    ? PrefetchState::StorageFull
                                      : PrefetchState::Finished;
  LOG(LINFO, ("Prefetch ended:", static_cast<int>(state), "done", m_prefetchDone.load(), "of", job.m_tiles.size(),
              "failed", m_prefetchFailed.load(), "bytes", m_prefetchBytes.load()));

  // What the area holds now, whatever was there before: the zone list shows it.
  job.m_result.m_state = state;
  for (auto const & tile : job.m_tiles)
  {
    uint64_t size = 0;
    if (Platform::GetFileSizeByFullPath(job.m_offlineDir + tile.GetFileName(), size))
    {
      ++job.m_result.m_storedTiles;
      job.m_result.m_bytes += size;
    }
  }
  // Before the state leaves Running, so whoever sees the end also sees what onDone recorded.
  if (job.m_onDone)
    job.m_onDone(job.m_result);

  // Last statement: once the state leaves Running, StartPrefetch may join this thread.
  m_prefetchState = static_cast<uint8_t>(state);
}

bool RasterTileProvider::AdoptFromCache(std::string const & name, std::string const & destPath, uint64_t & size)
{
  std::lock_guard lock(m_cacheMutex);
  auto const it = m_cacheIndex.find(name);
  if (it == m_cacheIndex.end())
    return false;
  // Same volume: a rename, not a copy. Out of the cache index, so the LRU never deletes it.
  if (!base::RenameFileX(m_cacheDir + name, destPath))
    return false;
  size = it->second.m_size;
  m_cacheBytes -= std::min(m_cacheBytes, size);
  m_lru.erase(it->second.m_lruIt);
  m_cacheIndex.erase(it);
  return true;
}

RasterTileProvider::FetchResult RasterTileProvider::PrefetchOne(SourceTile const & src, PrefetchJob const & job,
                                                                uint64_t & bytesWritten)
{
  auto const fileName = src.GetFileName();
  std::string const destPath = job.m_offlineDir + fileName;
  if (!job.m_overwrite)
  {
    if (Platform::IsFileExistsByFullPath(destPath))
      return FetchResult::AlreadyStored;
    // Seen while browsing: move it instead of downloading it again.
    if (AdoptFromCache(fileName, destPath, bytesWritten))
      return FetchResult::Stored;
  }

  // The transport calls the handler on its own thread, possibly after a cancel or a timeout here:
  // the promise is shared and fulfilled at most once, so a late completion is harmless.
  auto promise = std::make_shared<std::promise<platform::HttpClient::Result>>();
  auto fulfilled = std::make_shared<std::atomic<bool>>(false);
  auto future = promise->get_future();
  TCancelFn const cancelFn = StartTransfer(SubstituteZXY(job.m_urlTemplate, src.m_z, src.m_x, src.m_y),
                                           [promise, fulfilled](platform::HttpClient::Result result)
  {
    if (!fulfilled->exchange(true))
      promise->set_value(std::move(result));
  });

  auto const deadline = std::chrono::steady_clock::now() + kPrefetchRequestDeadline;
  while (future.wait_for(kPrefetchPollPeriod) != std::future_status::ready)
  {
    bool const cancelled = m_prefetchCancel;
    if (cancelled || std::chrono::steady_clock::now() > deadline)
    {
      if (cancelFn)
        cancelFn();
      return cancelled ? FetchResult::Cancelled : FetchResult::Failed;
    }
  }

  auto const result = future.get();
  auto const & body = result.m_serverResponse;
  if (!result.m_success || result.m_errorCode != 200 || body.empty())
    return FetchResult::Failed;

  // Keep only real images: a server error page served with 200 must not poison the cache.
  int w = 0, h = 0, comp = 0;
  if (!stbi_info_from_memory(reinterpret_cast<stbi_uc const *>(body.data()), static_cast<int>(body.size()), &w, &h,
                             &comp))
    return FetchResult::Failed;

  // Keep the phone usable: stop before its free space drops under kMinFreeBytes.
  if (FreeBytes(job.m_offlineDir) < body.size() + kMinFreeBytes)
    return FetchResult::StorageFull;
  // Same temp + rename write as the cache: an update replaces the old file in one step.
  if (!WriteTileCache(destPath, body.data(), body.size()))
    return FetchResult::Failed;
  bytesWritten = body.size();
  return FetchResult::Stored;
}
