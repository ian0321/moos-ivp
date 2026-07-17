/*****************************************************************/
/*    FILE: WebTileEngine.h                                      */
/*                                                                */
/* Background downloader/decoder for Web-Mercator slippy-map     */
/* tiles (e.g. Google Satellite), used by MarineViewer to render */
/* a live online map instead of a pre-baked local TIFF. Network  */
/* I/O and JPEG decoding happen on worker threads; nothing here  */
/* touches OpenGL - the caller (GUI thread) uploads textures for */
/* tiles returned by drainCompleted() and reports back via       */
/* markTextureReady()/markFailed().                              */
/*****************************************************************/

#ifndef WEB_TILE_ENGINE_HEADER
#define WEB_TILE_ENGINE_HEADER

#include <string>
#include <vector>
#include <deque>
#include <map>
#include <set>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <atomic>

class WebTileEngine
{
public:
  WebTileEngine();
  ~WebTileEngine();

  // Must be set before start(); the worker threads read them. Both are
  // guarded by m_tiles_mutex because setProvider() may also be called at
  // runtime (the web-map layer toggle) while workers are reading it.
  void        setCacheDir(std::string dir);
  void        setProvider(std::string prov);
  std::string getProvider();

  // Drop every known tile and bump the generation, so a provider switch
  // re-fetches the whole view for the new layer instead of showing the
  // old layer's cached textures. The GL textures the dropped tiles held
  // are handed back via takeOrphanTextures() (deletion must happen on
  // the GL thread, which this class has no access to).
  void resetTiles();
  std::vector<unsigned int> takeOrphanTextures();

  // Monotonic counter bumped by resetTiles(). A DecodedTile carries the
  // generation it was fetched under; the GUI drops any whose generation
  // no longer matches (a tile that was in flight across a layer switch).
  unsigned long generation();

  void start(unsigned int num_workers=4);
  void stop();
  bool isRunning() const {return(m_running);}

  enum TileState {NOT_REQUESTED, PENDING, READY, FAILED};

  // Called once per visible tile, once per frame. Cheap no-op if the
  // tile is already known; otherwise queues it for background fetch.
  void touchTile(int z, int x, int y);

  TileState    getState(int z, int x, int y);
  unsigned int getTexture(int z, int x, int y);

  void markTextureReady(int z, int x, int y, unsigned int gl_tex_id);
  void markFailed(int z, int x, int y);

  struct DecodedTile {
    int  z, x, y;
    bool ok;
    int  width;
    int  height;
    unsigned long gen;   // engine generation this tile was fetched under
    std::vector<unsigned char> rgba;
  };
  // Drains up to max_items decoded tiles that finished since the last
  // call. Safe to call from the GUI thread only.
  std::vector<DecodedTile> drainCompleted(unsigned int max_items=8);

  // Forgets the least-recently-used READY tiles until at most max_ready
  // remain, returning the texture ids that were dropped. This class
  // never touches OpenGL, so deleting them is the caller's job (and has
  // to happen on the thread holding the GL context). A forgotten tile
  // is simply re-read from the disk cache if it is needed again.
  std::vector<unsigned int> evictStaleTextures(unsigned int max_ready);

  // Web-Mercator / OSM slippy-map tile math.
  static void   lonLatToTileXY(double lat, double lon, int zoom,
				double& tx, double& ty);
  static void   tileBounds(int x, int y, int zoom,
			    double& lat_n, double& lat_s,
			    double& lon_w, double& lon_e);
  static double metersPerPixel(double lat, int zoom);

private:
  struct TileKey {
    int z, x, y;
    bool operator<(const TileKey& o) const {
      if(z != o.z) return(z < o.z);
      if(x != o.x) return(x < o.x);
      return(y < o.y);
    }
  };
  struct TileRecord {
    TileState     state;
    unsigned int  gl_tex_id;
    unsigned long touch;      // m_touch_clock stamp, for LRU eviction
    double        fail_utc;   // when state last became FAILED, for retry backoff
    TileRecord() : state(NOT_REQUESTED), gl_tex_id(0), touch(0), fail_utc(0) {}
  };

  void workerLoop();
  bool fetchTileBytes(const TileKey& key, const std::string& provider,
		      std::vector<unsigned char>& bytes);
  std::string cachePath(const TileKey& key, const std::string& provider) const;
  std::string tileURL(const TileKey& key, const std::string& provider) const;

private:
  std::string m_provider;
  std::string m_cache_dir;

  std::mutex                    m_tiles_mutex;
  std::map<TileKey, TileRecord> m_tiles;
  unsigned long                 m_touch_clock;
  unsigned long                 m_generation;   // bumped on resetTiles()
  std::vector<unsigned int>     m_orphan_tex;    // tex ids awaiting GL-thread delete

  std::mutex                m_queue_mutex;
  std::condition_variable   m_queue_cv;
  std::deque<TileKey>       m_queue;
  std::set<TileKey>         m_enqueued;

  std::mutex                m_completed_mutex;
  std::deque<DecodedTile>   m_completed;

  std::vector<std::thread>  m_workers;
  std::atomic<bool>         m_running;
};

#endif
