#pragma once

#include "geometry/rect2d.hpp"

#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

// Registry of the areas downloaded for offline use by RasterTileProvider ("downloaded areas").
//
// The tiles of a zone live in the offline store, <root>/<source key>/z_x_y.tile (one folder per tiles
// address, see RasterTileProvider::SourceKey), which the browsing cache never evicts. A zone only
// records its rectangle and zoom range: its tile list is recomputed from them
// (RasterTileProvider::ListPrefetchTiles), so nothing per tile is stored here.
//
// The registry is the text file <root>/zones.tsv, one zone per line. It is thread-safe.
class RasterOfflineZones
{
public:
  struct Zone
  {
    uint32_t m_id = 0;
    std::string m_name;
    std::string m_sourceKey;  // RasterTileProvider::SourceKey of the tiles address
    m2::RectD m_rect;         // mercator
    int m_minZoom = 0;        // source (web-mercator) zooms, inclusive
    int m_maxZoom = 0;
    uint64_t m_tiles = 0;        // tiles in the area
    uint64_t m_storedTiles = 0;  // of which on disk after the last download
    uint64_t m_bytes = 0;        // size of those
    int64_t m_time = 0;          // end of the last download, seconds since the epoch; 0 = never ended
  };

  // root: the offline store folder, with a trailing slash (created on the first write).
  explicit RasterOfflineZones(std::string root);

  std::string const & GetRoot() const { return m_root; }
  // Folder of the tiles of one source, with a trailing slash.
  std::string GetSourceDir(std::string const & sourceKey) const { return m_root + sourceKey + "/"; }

  std::vector<Zone> List() const;
  std::optional<Zone> Get(uint32_t id) const;
  // Registers a zone under a new id (zone.m_id is ignored) and returns that id, 0 if it could not be saved.
  uint32_t Add(Zone zone);
  // Replaces the zone with the same id. False if there is none.
  bool Update(Zone const & zone);
  // Deletes the zone's tiles that no other zone of the same source covers, then the zone itself.
  // Returns the number of bytes freed, or nothing if there is no such zone.
  std::optional<uint64_t> Remove(uint32_t id);

  // Size of every tile in the offline store (all sources). Stats each file: call it off the UI thread.
  uint64_t ComputeStoreBytes() const;
  // Free space on the volume of the offline store, in bytes (0 if unknown).
  uint64_t GetFreeBytes() const;

  // Names are kept on one line in the registry file: tabs and line breaks become spaces.
  static std::string CleanName(std::string name);

private:
  void LoadLocked();
  bool SaveLocked() const;

  std::string const m_root;
  mutable std::mutex m_mutex;
  std::vector<Zone> m_zones;
  uint32_t m_nextId = 1;
};
