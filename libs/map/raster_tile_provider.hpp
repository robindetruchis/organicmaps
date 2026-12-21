#pragma once

#include "drape_frontend/tile_key.hpp"

#include "drape/drape_global.hpp"

#include "platform/http_client.hpp"

#include "geometry/rect2d.hpp"

#include <atomic>
#include <functional>
#include <utility>
#include <list>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

// Downloads XYZ raster tiles, caches encoded PNG/JPEG files under an LRU size cap,
// and delivers RGBA8 data to the tile-background renderer.
//
// Two stores on disk:
//  - the browsing cache (Params::m_cacheSubdir): tiles seen while browsing, LRU-evicted over the cap,
//    cleared when the URL changes;
//  - the offline store (Params::m_offlineSubdir/<SourceKey(url)>/): tiles of the areas downloaded
//    for offline use (StartPrefetch), never evicted, one folder per tiles address, so that changing
//    the URL keeps them. RasterOfflineZones records those areas and deletes them.
// A tile is looked up in the offline store of the current URL, then in the cache, then downloaded.
class RasterTileProvider
{
public:
  struct Params
  {
    // URL template that must contain the {z}, {x}, {y} placeholders.
    std::string m_urlTemplate;
    // Sub-directory under Platform::WritableDir() used for the on-disk tile cache.
    std::string m_cacheSubdir = "bg_tiles";
    // Sub-directory under Platform::WritableDir() of the offline store (one sub-folder per source).
    std::string m_offlineSubdir = "bg_offline";
    // Minimum source (web-mercator) zoom to request. Tiles below it are skipped (low zooms are
    // often near-empty / look bad for this endpoint).
    int m_minZoom = 0;
    // Maximum source (web-mercator) zoom available on the server. Deeper OM tiles reuse a
    // sub-rect of the ancestor tile at this zoom.
    int m_maxZoom = 19;
    // Optional WGS84 coverage box; tiles fully outside it are skipped (avoids 404 spam).
    double m_minLat = -90.0;
    double m_maxLat = 90.0;
    double m_minLon = -180.0;
    double m_maxLon = 180.0;
    // Upper bound on the on-disk tile cache. Once exceeded, least-recently-used tiles are evicted.
    uint64_t m_maxCacheBytes = 100ull * 1024 * 1024;  // 100 MB
  };

  // Delivers decoded RGBA8 pixels for an OM tile. Invoked on a background thread.
  // Mirrors the df::DrapeEngine::AddTileBackgroundImage + SetTileBackgroundData call pair:
  //   AddTileBackgroundImage(tileKey, imageUid, width, height, RGBA8, mode, std::move(rgba));
  //   SetTileBackgroundData(tileKey, imageUid, rect);
  using TReadyFn =
      std::function<void(df::TileKey const & tileKey, dp::BackgroundMode mode, std::string const & imageUid,
                         uint32_t width, uint32_t height, m2::RectF const & rect, std::vector<uint8_t> && rgba)>;
  using TCancelFn = std::function<void()>;
  // Injectable transport start function. Production uses HttpClient; tests keep and complete the
  // handlers in a controlled order to exercise cancellation and concurrent completion races.
  using TDownloadFn =
      std::function<TCancelFn(std::string const & url, platform::HttpClient::CompletionHandler handler)>;

  RasterTileProvider(Params params, TReadyFn onReady, TDownloadFn downloadFn = {});
  // Stops a running prefetch and waits for its threads.
  ~RasterTileProvider();

  // Called on the render thread for every newly visible tile. Schedules cache reads on the File
  // thread and starts asynchronous downloads on a cache miss.
  bool RequestTile(df::TileKey const & tileKey, dp::BackgroundMode mode);

  // Called on the render thread when a tile scrolls out of view; drops a not-yet-delivered
  // request so it is neither bound nor uploaded once it finishes.
  void CancelTile(df::TileKey const & tileKey, dp::BackgroundMode mode);

  // Live-updates m_params.m_urlTemplate and m_params.m_maxCacheBytes (thread-safe). When the URL
  // changes the browsing cache is cleared, since cached z/x/y now map to a different source; the
  // offline store is kept (its tiles sit in the folder of their own source).
  void Reconfigure(std::string urlTemplate, uint64_t maxCacheBytes);

  // Stable short name of a tiles address: 16 hex digits of its 64-bit FNV-1a hash. Names the offline
  // store folder of that source (std::hash is not stable across library versions).
  static std::string SourceKey(std::string const & urlTemplate);
  // Offline store folder of the current URL, with a trailing slash.
  std::string GetOfflineDir() const;

  // Live-updates the maximum source zoom (thread-safe). The cache stays valid: z/x/y still name the
  // same source tiles. Deeper OM tiles then reuse a sub-rect of the ancestor tile at this zoom.
  void SetMaxZoom(int maxZoom);

  // Source web-mercator XYZ tile plus the UV sub-rect within it that the given OM tile maps to.
  struct SourceTile
  {
    int m_z = -1;
    int m_x, m_y;
    m2::RectF m_rect{0, 0, 1, 1};
    bool IsValid() const { return m_z >= 0; }
    // "z/x/y": image dedup key handed to drape (over-zoom siblings share their ancestor's uid).
    std::string GetUid() const;
    // "z_x_y.tile": on-disk cache key / file name (format-neutral extension; stb sniffs the content).
    std::string GetFileName() const;
  };

  // Maps an OM tile (x, y, zoomLevel) onto its web-mercator XYZ tile. Pure function (no provider
  // state) so it can be unit-tested directly. The OM tile's m_x/m_y MUST be in the 2^(m_zoomLevel-1)
  // grid; feeding indices from a coarser (clamped) grid yields a wrong web tile. Tiles below minZoom
  // or outside the vertical world extent come back with IsValid() == false; tiles deeper than maxZoom
  // sample a sub-rect of the maxZoom ancestor (m_rect).
  static SourceTile ToSourceTile(df::TileKey const & tileKey, int minZoom, int maxZoom);

  // ---- Offline prefetch ("download the displayed area") ----
  // A prefetch downloads into the offline store every source tile that intersects a mercator rect, for
  // a zoom range, so the area renders later without network. Tiles already stored are skipped (unless
  // overwritten), and tiles of the browsing cache are moved into the store instead of downloaded. It
  // runs on its own background threads and never touches the renderer.
  enum class PrefetchState : uint8_t
  {
    Idle = 0,         // never started
    Running = 1,      // in progress
    Finished = 2,     // every tile processed (some may have failed, see m_failed)
    Cancelled = 3,    // stopped by CancelPrefetch (or a URL change)
    StorageFull = 4,  // stopped: less than kMinFreeBytes would be left on the phone
  };
  struct PrefetchProgress
  {
    PrefetchState m_state = PrefetchState::Idle;
    uint32_t m_total = 0;   // tiles in the area, cached ones included
    uint32_t m_done = 0;    // tiles processed: downloaded, already cached or failed
    uint32_t m_failed = 0;  // download or decode failures
    uint64_t m_bytes = 0;   // bytes written to the cache by this prefetch
  };
  // Refuse areas above this tile count (several GB for most sources).
  static uint32_t constexpr kMaxPrefetchTiles = 100000;
  // A prefetch stops before the free space of the phone drops under this.
  static uint64_t constexpr kMinFreeBytes = 100ull * 1024 * 1024;

  // Outcome of a prefetch, handed to its done callback on the prefetch thread when it ends, before
  // GetPrefetchProgress leaves Running.
  struct PrefetchResult
  {
    PrefetchState m_state = PrefetchState::Idle;
    std::string m_sourceKey;     // SourceKey of the URL the tiles came from
    int m_minZoom = 0;           // zoom range actually fetched (see GetPrefetchZooms)
    int m_maxZoom = 0;
    uint64_t m_tiles = 0;        // tiles in the area
    uint64_t m_storedTiles = 0;  // of which in the offline store at the end
    uint64_t m_bytes = 0;        // size of those
  };
  using TPrefetchDoneFn = std::function<void(PrefetchResult const & result)>;

  // Number of web-mercator tiles of [minZoom, maxZoom] that intersect the mercator rect.
  static uint64_t CountPrefetchTiles(m2::RectD const & mercatorRect, int minZoom, int maxZoom);
  // Those tiles, coarsest zoom first (a partial prefetch is then still useful at low zooms).
  static std::vector<SourceTile> ListPrefetchTiles(m2::RectD const & mercatorRect, int minZoom, int maxZoom);
  // True when the tile belongs to the prefetch of [minZoom, maxZoom] over the rect.
  static bool IsTileInArea(SourceTile const & tile, m2::RectD const & mercatorRect, int minZoom, int maxZoom);

  // Zoom range a prefetch of [minZoom, maxZoom] really fetches: the renderer never asks below zoom 1
  // or Params::m_minZoom, nor above the current maximum zoom. Empty when min > max.
  std::pair<int, int> GetPrefetchZooms(int minZoom, int maxZoom) const;

  // Starts the prefetch of [minZoom, maxZoom] (clamped by GetPrefetchZooms) over the rect into the
  // offline store of the current URL. overwrite: download every tile again (area update). onDone is
  // called once when it ends. Returns false if one is already running, no URL is set, or the tile
  // count is 0 or above kMaxPrefetchTiles.
  bool StartPrefetch(m2::RectD const & mercatorRect, int minZoom, int maxZoom, bool overwrite = false,
                     TPrefetchDoneFn onDone = {});
  // Asks a running prefetch to stop; in-flight requests are cancelled. Does not wait.
  void CancelPrefetch();
  PrefetchProgress GetPrefetchProgress() const;

private:
  // Starts the transport (injected m_downloadFn or HttpClient) and returns its cancel function.
  TCancelFn StartTransfer(std::string const & url, platform::HttpClient::CompletionHandler handler);

  // ---- Prefetch internals ----
  enum class FetchResult
  {
    Stored,         // downloaded (or moved from the browsing cache) into the offline store
    AlreadyStored,  // nothing to do
    Failed,         // HTTP error, timeout, not an image, or write failure
    StorageFull,    // not written: the phone would keep less than kMinFreeBytes
    Cancelled,      // the prefetch was cancelled while waiting
  };
  // What a prefetch thread works on.
  struct PrefetchJob
  {
    std::vector<SourceTile> m_tiles;
    std::string m_urlTemplate;
    std::string m_offlineDir;  // destination folder, with a trailing slash
    bool m_overwrite = false;
    PrefetchResult m_result;   // filled with the source, zooms and tile count at the start
    TPrefetchDoneFn m_onDone;
  };
  // Blocking download of one tile into the offline store (polls the cancel flag while waiting).
  FetchResult PrefetchOne(SourceTile const & src, PrefetchJob const & job, uint64_t & bytesWritten);
  // Body of the prefetch thread: waits for the cache scan, runs the download workers, then reports.
  void RunPrefetch(PrefetchJob job);
  // Waits for the prefetch thread to end (it must have finished or been cancelled).
  void JoinPrefetch();
  // Moves a tile of the browsing cache into the offline store (no download). False if not cached.
  bool AdoptFromCache(std::string const & name, std::string const & destPath, uint64_t & size);

  // Starts a non-blocking HTTP request; its completion handler decodes, caches and delivers the tile.
  void StartDownload(df::TileKey const & tileKey, dp::BackgroundMode mode, std::string const & url,
                     SourceTile const & src, uint64_t requestId);

  bool IsActive(df::TileKey const & tileKey, uint64_t requestId) const;
  // Removes a specific request instance. An older completion must not remove a replacement request
  // for the same coordinate.
  bool DropActive(df::TileKey const & tileKey, uint64_t requestId);
  void AttachCancel(df::TileKey const & tileKey, uint64_t requestId, TCancelFn cancelFn);

  // Scans the cache dir (posted to the File thread from the constructor, ahead of any cache read)
  // and seeds the LRU order by file time.
  void InitDiskCache();
  // Marks a cached tile (by file name) as most-recently-used (on a cache hit).
  void TouchCacheEntry(std::string const & name);
  // Registers a freshly-written tile (by file name), then evicts least-recently-used files over the cap.
  void AddCacheEntry(std::string const & name, uint64_t size);
  // Evicts oldest entries until the total is within the cap. Caller must hold m_cacheMutex.
  void EvictDiskCacheLocked();
  // Deletes every cached file and resets the index. Caller must hold m_cacheMutex.
  void ClearDiskCacheLocked();

  static void LogConfig(std::string const & urlTemplate, uint64_t maxCacheBytes);

  // Non-const: Reconfigure() mutates m_urlTemplate (under m_activeMutex) and m_maxCacheBytes
  // (under m_cacheMutex). All other fields are immutable after construction.
  Params m_params;
  TReadyFn const m_onReady;
  TDownloadFn const m_downloadFn;
  std::string m_cacheDir;
  std::string m_offlineRoot;  // offline store, all sources, with a trailing slash
  std::string m_offlineDir;   // offline store of the current URL; guarded by m_activeMutex

  mutable std::mutex m_activeMutex;
  struct ActiveRequest
  {
    uint64_t m_id = 0;
    uint64_t m_clientGeneration = 0;
    TCancelFn m_cancelFn;
  };
  std::unordered_map<df::TileKey, ActiveRequest> m_active;
  uint64_t m_nextRequestId = 0;

  // On-disk cache index, keyed by tile file name. m_lru orders names front (LRU) -> back (MRU);
  // m_cacheBytes is the tracked total. Guarded by m_cacheMutex.
  std::mutex m_cacheMutex;
  std::list<std::string> m_lru;

  // One on-disk cache file: its byte size and its node in the LRU list (front == least recent).
  struct CacheEntry
  {
    uint64_t m_size = 0;
    std::list<std::string>::iterator m_lruIt;
  };
  std::unordered_map<std::string, CacheEntry> m_cacheIndex;

  uint64_t m_cacheBytes = 0;

  // Maximum source zoom, read on the render thread and updated by SetMaxZoom (m_params.m_maxZoom
  // only seeds it).
  std::atomic<int> m_maxZoom;
  // Set once InitDiskCache has indexed the existing files: the prefetch waits for it, so that a tile
  // it moves out of the cache is known to the cache index.
  std::atomic<bool> m_cacheReady{false};

  // Prefetch state. m_prefetchMutex serializes starting and joining m_prefetchThread; the progress
  // counters are atomics read by the UI while the workers update them.
  std::mutex m_prefetchMutex;
  std::thread m_prefetchThread;
  std::atomic<bool> m_prefetchCancel{false};
  std::atomic<uint8_t> m_prefetchState{static_cast<uint8_t>(PrefetchState::Idle)};
  std::atomic<uint32_t> m_prefetchTotal{0};
  std::atomic<uint32_t> m_prefetchDone{0};
  std::atomic<uint32_t> m_prefetchFailed{0};
  std::atomic<uint64_t> m_prefetchBytes{0};
};
