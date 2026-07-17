/*****************************************************************/
/*    FILE: WebTileEngine.cpp                                    */
/*****************************************************************/

#include <cmath>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <algorithm>
#include <utility>
#include <fstream>
#include <sstream>
#include <sys/stat.h>
#include <curl/curl.h>

#include "WebTileEngine.h"
#include "stb_image.h"

using namespace std;

namespace {
  const double PI = 3.14159265358979323846;

  // Downloads/decodes get a generous but bounded timeout so a dead
  // network never wedges a worker thread indefinitely.
  const long   k_connect_timeout_secs = 4;
  const long   k_total_timeout_secs   = 8;

  // How long a tile that failed to fetch is left alone before being
  // tried again. Without this, a tile that is visible while the network
  // is down gets re-queued on every single frame.
  const double k_retry_backoff_secs = 20.0;

  double nowUTC()
  {
    return(static_cast<double>(time(0)));
  }

  size_t curlWriteCB(void* contents, size_t size, size_t nmemb, void* userp)
  {
    vector<unsigned char>* buf = static_cast<vector<unsigned char>*>(userp);
    size_t total = size * nmemb;
    const unsigned char* bytes = static_cast<const unsigned char*>(contents);
    buf->insert(buf->end(), bytes, bytes + total);
    return(total);
  }

  // Minimal recursive mkdir, POSIX only (matches the rest of this app's
  // Linux/Mac assumptions - see lib_marineview/CMakeLists.txt).
  void makeDirRecursive(const string& path)
  {
    string accum;
    size_t pos = 0;
    if(path.empty())
      return;
    if(path[0] == '/') {
      accum = "/";
      pos = 1;
    }
    while(pos <= path.size()) {
      size_t next = path.find('/', pos);
      if(next == string::npos)
	next = path.size();
      accum += path.substr(pos, next - pos);
      if(!accum.empty())
	mkdir(accum.c_str(), 0755);
      accum += "/";
      pos = next + 1;
    }
  }

  string dirnameOf(const string& path)
  {
    size_t slash = path.find_last_of('/');
    if(slash == string::npos)
      return("");
    return(path.substr(0, slash));
  }
}

//---------------------------------------------------------
// Constructor / Destructor

WebTileEngine::WebTileEngine()
{
  m_provider = "google_satellite";
  const char* home = getenv("HOME");
  m_cache_dir = (home ? string(home) : string(".")) + "/.moos-ivp-tilecache";
  m_running = false;
  m_touch_clock = 0;
  m_generation = 0;

  // curl_global_init() is not thread-safe and must run exactly once
  // before any easy handle is used. call_once guarantees that even if
  // two engines are ever constructed concurrently.
  static once_flag curl_once;
  call_once(curl_once, [](){ curl_global_init(CURL_GLOBAL_DEFAULT); });
}

WebTileEngine::~WebTileEngine()
{
  stop();
}

//---------------------------------------------------------
// Procedure: setCacheDir() / setProvider() / getProvider()
//   Note: Guarded because setProvider() is called at runtime (the
//         web-map layer toggle) while worker threads read m_provider.

void WebTileEngine::setCacheDir(string dir)
{
  lock_guard<mutex> lock(m_tiles_mutex);
  m_cache_dir = dir;
}

void WebTileEngine::setProvider(string prov)
{
  lock_guard<mutex> lock(m_tiles_mutex);
  m_provider = prov;
}

string WebTileEngine::getProvider()
{
  lock_guard<mutex> lock(m_tiles_mutex);
  return(m_provider);
}

//---------------------------------------------------------
// Procedure: generation()

unsigned long WebTileEngine::generation()
{
  lock_guard<mutex> lock(m_tiles_mutex);
  return(m_generation);
}

//---------------------------------------------------------
// Procedure: resetTiles()
//   Purpose: Forget every tile and bump the generation so the whole
//            view re-fetches for a newly selected layer. The GL
//            textures the dropped tiles held are stashed for the GUI
//            thread to delete (see takeOrphanTextures()); a worker that
//            was mid-fetch across this reset will deliver a tile tagged
//            with the old generation, which the GUI then discards.

void WebTileEngine::resetTiles()
{
  {
    lock_guard<mutex> lock(m_tiles_mutex);
    map<TileKey, TileRecord>::iterator p;
    for(p=m_tiles.begin(); p!=m_tiles.end(); ++p) {
      if((p->second.state == READY) && (p->second.gl_tex_id != 0))
	m_orphan_tex.push_back(p->second.gl_tex_id);
    }
    m_tiles.clear();
    m_generation++;
  }
  {
    lock_guard<mutex> lock(m_queue_mutex);
    m_queue.clear();
    m_enqueued.clear();
  }
  {
    lock_guard<mutex> lock(m_completed_mutex);
    m_completed.clear();
  }
}

//---------------------------------------------------------
// Procedure: takeOrphanTextures()

vector<unsigned int> WebTileEngine::takeOrphanTextures()
{
  lock_guard<mutex> lock(m_tiles_mutex);
  vector<unsigned int> out;
  out.swap(m_orphan_tex);
  return(out);
}

//---------------------------------------------------------
// Procedure: start()

void WebTileEngine::start(unsigned int num_workers)
{
  if(m_running)
    return;
  m_running = true;
  for(unsigned int i=0; i<num_workers; i++)
    m_workers.push_back(thread(&WebTileEngine::workerLoop, this));
}

//---------------------------------------------------------
// Procedure: stop()

void WebTileEngine::stop()
{
  if(!m_running)
    return;
  m_running = false;
  m_queue_cv.notify_all();
  for(unsigned int i=0; i<m_workers.size(); i++) {
    if(m_workers[i].joinable())
      m_workers[i].join();
  }
  m_workers.clear();
}

//---------------------------------------------------------
// Procedure: touchTile()

void WebTileEngine::touchTile(int z, int x, int y)
{
  TileKey key{z, x, y};

  unique_lock<mutex> tlock(m_tiles_mutex);
  TileRecord& rec = m_tiles[key];
  rec.touch = ++m_touch_clock;

  bool needs_fetch = false;
  if(rec.state == NOT_REQUESTED)
    needs_fetch = true;
  // A failed tile is worth another try - the network may have come back
  // - but only after a backoff. This is touched once per visible tile
  // per frame, so retrying immediately would mean re-queueing every
  // visible tile several times a second for as long as the network is
  // down.
  else if(rec.state == FAILED)
    needs_fetch = ((nowUTC() - rec.fail_utc) >= k_retry_backoff_secs);

  if(!needs_fetch)
    return;
  rec.state = PENDING;
  tlock.unlock();

  unique_lock<mutex> qlock(m_queue_mutex);
  if(m_enqueued.find(key) != m_enqueued.end())
    return;
  m_enqueued.insert(key);
  m_queue.push_back(key);
  qlock.unlock();
  m_queue_cv.notify_one();
}

//---------------------------------------------------------
// Procedure: getState() / getTexture()

WebTileEngine::TileState WebTileEngine::getState(int z, int x, int y)
{
  TileKey key{z, x, y};
  lock_guard<mutex> lock(m_tiles_mutex);
  map<TileKey, TileRecord>::iterator it = m_tiles.find(key);
  if(it == m_tiles.end())
    return(NOT_REQUESTED);
  return(it->second.state);
}

unsigned int WebTileEngine::getTexture(int z, int x, int y)
{
  TileKey key{z, x, y};
  lock_guard<mutex> lock(m_tiles_mutex);
  map<TileKey, TileRecord>::iterator it = m_tiles.find(key);
  if(it == m_tiles.end())
    return(0);
  // Asking for the texture means it is about to be drawn, which is what
  // LRU should count as a use. touchTile() only covers tiles at the
  // current zoom, so without this the coarser tiles being drawn as
  // stand-ins would look idle and be evicted first.
  it->second.touch = ++m_touch_clock;
  return(it->second.gl_tex_id);
}

//---------------------------------------------------------
// Procedure: markTextureReady() / markFailed()
//   Note: Called from the GUI thread after it uploads the pixel
//         buffer for a tile returned by drainCompleted().

void WebTileEngine::markTextureReady(int z, int x, int y, unsigned int gl_tex_id)
{
  TileKey key{z, x, y};
  lock_guard<mutex> lock(m_tiles_mutex);
  TileRecord& rec = m_tiles[key];
  rec.state      = READY;
  rec.gl_tex_id  = gl_tex_id;
  // Stamp it: the record may have just been recreated by this very
  // lookup (if the tile was evicted while its fetch was in flight), and
  // a touch of 0 would make a brand new texture the next to go.
  rec.touch      = ++m_touch_clock;
}

void WebTileEngine::markFailed(int z, int x, int y)
{
  TileKey key{z, x, y};
  lock_guard<mutex> lock(m_tiles_mutex);
  TileRecord& rec = m_tiles[key];
  rec.state    = FAILED;
  rec.fail_utc = nowUTC();
}

//---------------------------------------------------------
// Procedure: drainCompleted()

vector<WebTileEngine::DecodedTile> WebTileEngine::drainCompleted(unsigned int max_items)
{
  vector<DecodedTile> result;
  lock_guard<mutex> lock(m_completed_mutex);
  while(!m_completed.empty() && result.size() < max_items) {
    // Moved, not copied: each entry carries a 256KB decoded pixel buffer.
    result.push_back(std::move(m_completed.front()));
    m_completed.pop_front();
  }
  return(result);
}

//---------------------------------------------------------
// Procedure: evictStaleTextures()

vector<unsigned int> WebTileEngine::evictStaleTextures(unsigned int max_ready)
{
  vector<unsigned int> dead_tex_ids;
  lock_guard<mutex> lock(m_tiles_mutex);

  // Only READY tiles are considered: they are the ones holding a
  // texture, and dropping a PENDING one would just race the worker
  // that is about to deliver it.
  vector<pair<unsigned long, TileKey> > ready;
  map<TileKey, TileRecord>::iterator p;
  for(p=m_tiles.begin(); p!=m_tiles.end(); ++p) {
    if(p->second.state == READY)
      ready.push_back(make_pair(p->second.touch, p->first));
  }
  if(ready.size() <= max_ready)
    return(dead_tex_ids);

  sort(ready.begin(), ready.end());

  unsigned int drop_cnt = ready.size() - max_ready;
  for(unsigned int i=0; i<drop_cnt; i++) {
    map<TileKey, TileRecord>::iterator q = m_tiles.find(ready[i].second);
    if(q == m_tiles.end())
      continue;
    dead_tex_ids.push_back(q->second.gl_tex_id);
    m_tiles.erase(q);
  }
  return(dead_tex_ids);
}

//---------------------------------------------------------
// Procedure: cachePath() / tileURL()

string WebTileEngine::cachePath(const TileKey& key, const string& provider) const
{
  ostringstream ss;
  ss << m_cache_dir << "/" << provider << "/" << key.z
     << "/" << key.x << "/" << key.y << ".jpg";
  return(ss.str());
}

string WebTileEngine::tileURL(const TileKey& key, const string& provider) const
{
  // Google's unofficial "mt" tile endpoint (same x/y/z scheme as the
  // standard OSM slippy-map tiles). The lyrs= code selects the layer:
  // 's' = satellite imagery, 'm' = roadmap/street. Rotate across the
  // four sub-domains just to spread load a bit.
  string lyrs = "s";
  if(provider == "google_roadmap")
    lyrs = "m";

  int host_ix = ((key.x + key.y) % 4 + 4) % 4;
  ostringstream ss;
  ss << "https://mt" << host_ix << ".google.com/vt/lyrs=" << lyrs
     << "&x=" << key.x << "&y=" << key.y << "&z=" << key.z;
  return(ss.str());
}

//---------------------------------------------------------
// Procedure: fetchTileBytes()
//   Purpose: Returns raw (still-encoded) image bytes for a tile,
//            preferring an on-disk cache hit over the network.

bool WebTileEngine::fetchTileBytes(const TileKey& key, const string& provider,
				   vector<unsigned char>& bytes)
{
  string cache_file = cachePath(key, provider);

  ifstream cached(cache_file.c_str(), ios::binary);
  if(cached.good()) {
    cached.seekg(0, ios::end);
    long len = static_cast<long>(cached.tellg());
    if(len > 0) {
      bytes.resize(len);
      cached.seekg(0, ios::beg);
      cached.read(reinterpret_cast<char*>(&bytes[0]), len);
      return(true);
    }
  }

  CURL* curl = curl_easy_init();
  if(!curl)
    return(false);

  string url = tileURL(key, provider);
  bytes.clear();

  curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curlWriteCB);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &bytes);
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, k_connect_timeout_secs);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT, k_total_timeout_secs);
  curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
  curl_easy_setopt(curl, CURLOPT_USERAGENT, "pMarineViewer/1.0 (MOOS-IvP)");
  curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);

  CURLcode res = curl_easy_perform(curl);

  long http_code = 0;
  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
  curl_easy_cleanup(curl);

  if((res != CURLE_OK) || (http_code != 200) || bytes.empty())
    return(false);

  makeDirRecursive(dirnameOf(cache_file));
  ofstream out(cache_file.c_str(), ios::binary);
  if(out.good())
    out.write(reinterpret_cast<const char*>(&bytes[0]), bytes.size());

  return(true);
}

//---------------------------------------------------------
// Procedure: workerLoop()

void WebTileEngine::workerLoop()
{
  while(m_running) {
    TileKey key{0,0,0};
    {
      unique_lock<mutex> qlock(m_queue_mutex);
      m_queue_cv.wait(qlock, [this]{ return(!m_queue.empty() || !m_running); });
      if(!m_running)
	return;
      key = m_queue.front();
      m_queue.pop_front();
      m_enqueued.erase(key);
    }

    // Snapshot the provider and generation together, so the URL fetched
    // and the generation the result is tagged with always agree even if
    // the layer is toggled while this job is being picked up.
    unsigned long gen;
    string provider;
    {
      lock_guard<mutex> lock(m_tiles_mutex);
      gen      = m_generation;
      provider = m_provider;
    }

    DecodedTile tile;
    tile.z = key.z;
    tile.x = key.x;
    tile.y = key.y;
    tile.ok = false;
    tile.width = 0;
    tile.height = 0;
    tile.gen = gen;

    vector<unsigned char> raw;
    if(fetchTileBytes(key, provider, raw)) {
      int w=0, h=0, channels=0;
      unsigned char* pix = stbi_load_from_memory(&raw[0], (int)raw.size(),
						  &w, &h, &channels, STBI_rgb_alpha);
      if(pix) {
	// Slippy-map tiles are 256x256. Bound the dimensions before the
	// w*h*4 sizing so an unexpected (or hostile) oversized response
	// can't overflow the int product into a negative length.
	if((w > 0) && (h > 0) && (w <= 1024) && (h <= 1024)) {
	  tile.width  = w;
	  tile.height = h;
	  tile.rgba.assign(pix, pix + (w*h*4));
	  tile.ok = true;
	}
	stbi_image_free(pix);
      }
    }

    lock_guard<mutex> clock(m_completed_mutex);
    m_completed.push_back(tile);
  }
}

//---------------------------------------------------------
// Procedure: lonLatToTileXY() [static]
//   Note: Standard Web-Mercator / OSM slippy-map tile formula.
//         Returns fractional tile coords; caller floors as needed.

void WebTileEngine::lonLatToTileXY(double lat, double lon, int zoom,
				    double& tx, double& ty)
{
  double n = pow(2.0, zoom);
  tx = (lon + 180.0) / 360.0 * n;

  double lat_rad = lat * PI / 180.0;
  ty = (1.0 - asinh(tan(lat_rad)) / PI) / 2.0 * n;
}

//---------------------------------------------------------
// Procedure: tileBounds() [static]

void WebTileEngine::tileBounds(int x, int y, int zoom,
				double& lat_n, double& lat_s,
				double& lon_w, double& lon_e)
{
  double n = pow(2.0, zoom);

  lon_w = (double)(x)   / n * 360.0 - 180.0;
  lon_e = (double)(x+1) / n * 360.0 - 180.0;

  double lat_rad_n = atan(sinh(PI * (1.0 - 2.0 * (double)(y)   / n)));
  double lat_rad_s = atan(sinh(PI * (1.0 - 2.0 * (double)(y+1) / n)));
  lat_n = lat_rad_n * 180.0 / PI;
  lat_s = lat_rad_s * 180.0 / PI;
}

//---------------------------------------------------------
// Procedure: metersPerPixel() [static]

double WebTileEngine::metersPerPixel(double lat, int zoom)
{
  double lat_rad = lat * PI / 180.0;
  return(156543.03392 * cos(lat_rad) / pow(2.0, zoom));
}
