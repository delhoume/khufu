// Copyright (c) 2024 Frederic Delhoume
// All rights reserved

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <signal.h>
#include <time.h>

#include "mongoose.h"

extern "C" {
#include <jpeglib.h>
#include <tiffio.h>
#include <zlib.h>
}

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

#include "json.hpp"

using namespace nlohmann;

#if !defined(APPDIR)
#define APPDIR "app"
#endif

enum OutFormat { JPG = 0, PNG = 1 };

static int s_log_level = MG_LL_INFO;
static int s_listening_port = 8000;
static int s_listening_port_external = s_listening_port;
static const char *s_listening_address = "0.0.0.0";
char s_image_folder[256] = ".";
char s_root_folder[256] = ".";

static const unsigned int jpeg_quality = 75;

static struct mg_fs filtered_fs;

struct list_context {
  void (*fn)(const char *, void *);
  void *data;
};

static void filter_list_entry(const char *name, void *data) {
  list_context *context = (list_context *)data;
  if (name[0] != '.' || name[1] != '_')
    context->fn(name, context->data);
}

static void filtered_list(const char *path, void (*fn)(const char *, void *),
                          void *data) {
  list_context context = {fn, data};
  mg_fs_posix.ls(path, filter_list_entry, &context);
}

// Handle interrupts, like Ctrl-C
static int s_signo;
static void signal_handler(int signo) { s_signo = signo; }

// could be directly the connection if no more than one field is necessary
typedef struct khufu_context {
  struct mg_connection *c;
} khufu_context;

void khufu_write(void *context, void *data, int size) {
  khufu_context *kcontext = (khufu_context *)context;
  struct mg_connection *c = kcontext->c;
  mg_send(c, data, size);
}

struct jpeg_compress_struct cinfo;
struct jpeg_error_mgr jerr;
unsigned char *lpRowBuffer[1];
unsigned long mem_size = 0;
unsigned char *mem = 0;

static void emitJPEG(struct mg_connection *c, int width, int height, int comp,
                     int isvswap, unsigned char *data) {
  MG_VERBOSE(("Using JPEGLib"));
  cinfo.err = jpeg_std_error(&jerr);
  jpeg_create_compress(&cinfo);
  cinfo.image_width = width;
  cinfo.image_height = height;
  cinfo.input_components = comp;
  cinfo.in_color_space =
      comp == 4 ? JCS_EXT_RGBX : (comp == 3 ? JCS_RGB : JCS_GRAYSCALE);

  jpeg_set_defaults(&cinfo);
  jpeg_set_quality(&cinfo, jpeg_quality, TRUE);
  jpeg_mem_dest(&cinfo, &mem, &mem_size);
  jpeg_start_compress(&cinfo, TRUE);
  /* Write every scanline ... */
  while (cinfo.next_scanline < cinfo.image_height) {
    unsigned int offset =
        isvswap
            ? ((cinfo.image_height - 1 - cinfo.next_scanline) * width * comp)
            : (cinfo.next_scanline * width * comp);
    lpRowBuffer[0] = data + offset;
    jpeg_write_scanlines(&cinfo, lpRowBuffer, 1);
  }

  jpeg_finish_compress(&cinfo);
}
// test with
// curl -vv http://0.0.0.0:8000/tile/mars_60_40_pyramid/1/34/56 -o tile.jpg

bool KhufuCheckTile(int position, int numtiles) {
  return (position >= 0) && (position < numtiles);
}

struct mg_str tileapi = mg_str("/tile/*/*/*/*");
struct mg_str idinfoapi = mg_str("/info/*");
struct mg_str infoapi = mg_str("/info");

struct TIFFInfo {
  TIFF *tifin = nullptr;
  int num_directories = -1;
  int current_directory = -1;
  bool tiled = false;
  uLong signature = 0;
};

static TIFFInfo cache;
static char error[256];

void cbError(struct mg_str &uri) {
  MG_ERROR(("%.*s -=> %s", uri.len, uri.buf, error));
}

json getFileProperties(const char *filename) {
  TIFFOpenOptions *opts = TIFFOpenOptionsAlloc();
  TIFF *tifin = TIFFOpenExt(filename, "r", opts);
  TIFFOpenOptionsFree(opts);
  if (tifin == nullptr) {
    mg_snprintf(error, sizeof(error), "could not open %s", filename);
    return json();
  }
  bool istiled = TIFFIsTiled(tifin);
  json imgj;
  int ndirs = TIFFNumberOfDirectories(tifin);
  imgj["nlevels"] = ndirs;
  imgj["filename"] = filename;
  imgj["tiled"] = (bool)istiled;
  uint16_t bits_per_sample;
  int16_t samples_per_pixel;
  TIFFGetFieldDefaulted(tifin, TIFFTAG_SAMPLESPERPIXEL, &samples_per_pixel);

  TIFFGetFieldDefaulted(tifin, TIFFTAG_BITSPERSAMPLE, &bits_per_sample);
  imgj["bitspersample"] = bits_per_sample;
  imgj["samplesperpixel"] = samples_per_pixel;
  if (istiled) {
    unsigned int tilewidth;
    unsigned int tileheight;
    TIFFGetField(tifin, TIFFTAG_TILEWIDTH, &tilewidth);
    TIFFGetField(tifin, TIFFTAG_TILELENGTH, &tileheight);
    imgj["tilewidth"] = tilewidth;
    imgj["tileheight"] = tileheight;
  }
  for (int d = 0; d < ndirs; ++d) {
    TIFFSetDirectory(tifin, d);
    //        fprintf(stderr, "info for %d\n", d);
    unsigned int imagewidth;
    unsigned int imageheight;

    TIFFGetField(tifin, TIFFTAG_IMAGEWIDTH, &imagewidth);
    TIFFGetField(tifin, TIFFTAG_IMAGELENGTH, &imageheight);
    imgj["levels"][d]["index"] = d;
    imgj["levels"][d]["width"] = imagewidth;
    imgj["levels"][d]["height"] = imageheight;

    unsigned int filetype;
    TIFFGetFieldDefaulted(tifin, TIFFTAG_SUBFILETYPE, &filetype);
    imgj["levels"][d]["full"] = filetype & FILETYPE_REDUCEDIMAGE ? false : true;
  }
  TIFFClose(tifin);
  return imgj;
}


// returns filtered ids
json buildList() {
  json j;
  char buf[256] = "";
  while (mg_fs_ls(&filtered_fs, s_image_folder, buf, sizeof(buf))) {
    size_t buflen = strlen(buf);
    if (buflen <= 4)
      continue;
    mg_str extension = mg_str_n(buf + buflen - 4, 4);
    mg_str tifext = mg_str(".tif");
    if (mg_strcasecmp(extension, tifext) == 0) {
      char filename[256];
      char id[256];
      memcpy(id, buf, buflen - 4);
      id[buflen - 4] = 0;
      mg_snprintf(filename, sizeof(filename), "%s/%s", s_image_folder, buf);
      j[id] = {};
      // fprintf(stderr, "Done buildlist\n%s %s\n", id, j.dump().c_str());
    }
  }
    return j;
}

// main url parse
static void cb_khufu(struct mg_connection *c, int ev, void *ev_data) {
  if (ev == MG_EV_ERROR) {
    printf("Error: %s", (char *)ev_data);
  } else if (ev  == MG_EV_HTTP_MSG) {
    struct mg_http_message *hm = (struct mg_http_message *)ev_data;
    struct mg_str *host = mg_http_get_header(hm, "Host");
    if (host) {
      struct mg_str uri = hm->uri;
      struct mg_str caps[5];
      uint64_t starttime = mg_millis();
      if (mg_match(uri, infoapi, caps)) {
        MG_INFO(("%M rest /info", mg_print_ip, c->rem));
        auto j = buildList();
        auto cpp_string = j.dump();
        mg_http_reply(c, 200, "Content-Type: application/json\r\n", "%s\n",
                      cpp_string.c_str());
      } else if (mg_match(uri, idinfoapi, caps)) {
        char id[256];
        char filename[256]; 
        mg_snprintf(id, sizeof(id), "%.*s", caps[0].len, caps[0].buf);
        mg_snprintf(filename, sizeof(filename), "%s/%s.tif", s_image_folder,
                    id);
        MG_INFO(("%M rest /info/id=%s", mg_print_ip, c->rem, id));

        auto fili = getFileProperties(filename);
        mg_http_reply(c, 200, "Content-Type: application/json\r\n", "%s\n",
                      fili.dump().c_str());
      } else if (mg_match(uri, tileapi, caps)) {
        char id[256];
        char filename[256];
        char buffer[16];
        mg_snprintf(id, sizeof(id), "%.*s", caps[0].len, caps[0].buf);
        mg_snprintf(filename, sizeof(filename), "%s/%s.tif", s_image_folder,
                    id);
        mg_snprintf(buffer, sizeof(buffer), "%.*s", caps[1].len, caps[1].buf);
        int level = atoi(buffer);
        mg_snprintf(buffer, sizeof(buffer), "%.*s", caps[2].len, caps[2].buf);
        int column = atoi(buffer);
        mg_snprintf(buffer, sizeof(buffer), "%.*s", caps[3].len, caps[3].buf);
        int len = caps[3].len;
        char *rowbuf = caps[3].buf;
        OutFormat outformat = JPG;
        int row = 0;
        if (len > 3 && rowbuf[len - 4] == '.') {
          char *extension = rowbuf + len - 3;
          if (extension[0] == 'p' && extension[1] == 'n' &&
              extension[2] == 'g') {
            outformat = PNG;
            buffer[len - 4] = 0;
          } else if (extension[0] == 'j' && extension[1] == 'p' &&
                     extension[2] == 'g') {
            outformat = JPG;
            buffer[len - 4] = 0;
          }
        }
        row = atoi(buffer);
        bool useSTB = false;
        if (outformat == PNG)
          useSTB = true;
        bool ok;

        if (level < 0 || column < 0 || row < 0) {
          mg_snprintf(error, sizeof(error), "Wrong format");
          cbError(uri);
          return;
        }
        MG_INFO(("%M rest /tile/id=%s/level=%d/row=%d/column=%d", mg_print_ip, c->rem, id,
                 level, row, column));
        uLong signature = adler32(0, (const Bytef *)caps[0].buf, caps[0].len);
        TIFF *tifin;
        if (signature != cache.signature) {
          TIFFClose(cache.tifin);
          TIFFOpenOptions *opts = TIFFOpenOptionsAlloc();
          tifin = TIFFOpenExt(filename, "r", opts);
          TIFFOpenOptionsFree(opts);
          if (tifin == nullptr) {
            mg_snprintf(error, sizeof(error), "could not open %s", filename);
            cbError(uri);
            return;
          }
          cache.tifin = tifin;
          cache.num_directories = TIFFNumberOfDirectories(tifin);
          cache.current_directory = 0;
          cache.tiled = TIFFIsTiled(tifin);
          cache.signature = signature;
          if (cache.tiled == false) {
            mg_snprintf(error, sizeof(error), "directory %d is not tiled",
                        level);
            cbError(uri);
            return;
          }
        }
        if (level >= cache.num_directories) {
          mg_snprintf(error, sizeof(error),
                      "directory number %d exceed limit %d", level,
                      cache.num_directories - 1);
          cbError(uri);
          return;
        }
        if (cache.current_directory != level) {
          TIFFSetDirectory(cache.tifin, level);
          cache.current_directory = level;
          // cache.tiled = TIFFIsTiled(tifin);
        }
        if (cache.tiled == false) {
          mg_snprintf(error, sizeof(error), "directory %d is not tiled", level);
          cbError(uri);
          return;
        }
        tifin = cache.tifin;
        unsigned int tilewidth;
        unsigned int tileheight;
        unsigned int imagewidth;
        unsigned int imageheight;
        uint16_t bits_per_sample;
        int16_t samples_per_pixel;
        TIFFGetField(tifin, TIFFTAG_IMAGEWIDTH, &imagewidth);
        TIFFGetField(tifin, TIFFTAG_IMAGELENGTH, &imageheight);
        TIFFGetField(tifin, TIFFTAG_TILEWIDTH, &tilewidth);
        TIFFGetField(tifin, TIFFTAG_TILELENGTH, &tileheight);
        TIFFGetFieldDefaulted(tifin, TIFFTAG_SAMPLESPERPIXEL,
                              &samples_per_pixel);
        TIFFGetFieldDefaulted(tifin, TIFFTAG_BITSPERSAMPLE, &bits_per_sample);

        unsigned int numtilesx = imagewidth / tilewidth;
        if (imagewidth % tilewidth)
          ++numtilesx;

        unsigned int numtilesy = imageheight / tileheight;
        if (imageheight % tileheight)
          ++numtilesy;

        if (KhufuCheckTile(column, numtilesx) == false) {
          mg_snprintf(error, sizeof(error), "bad column number %d, max is %d",
                      column, numtilesx - 1);
          cbError(uri);
          return;
        }
        if (KhufuCheckTile(row, numtilesy) == false) {
          mg_snprintf(error, sizeof(error), "bad row number %d, max is %d", row,
                      numtilesy - 1);
          cbError(uri);
          return;
        }

        unsigned char *data = nullptr;
        int vswap = 0;
        if (outformat == JPG && bits_per_sample == 8 &&
            samples_per_pixel == 1) {
          MG_DEBUG((" bps %d spp %d", bits_per_sample, samples_per_pixel));
          data = (unsigned char *)malloc(tilewidth * tileheight *
                                         samples_per_pixel);
          uint32_t tilenum = TIFFComputeTile(tifin, column * tilewidth,
                                             row * tileheight, 0, 0);
          ok = TIFFReadEncodedTile(tifin, tilenum, (uint32_t *)data,
                                   tilewidth * tileheight *
                                       samples_per_pixel) != -1;
        } else {
          //  all other formats
          MG_DEBUG(("ReadRGBATile bps %d spp %d", bits_per_sample,
                    samples_per_pixel));
          samples_per_pixel = 4;
          data = (unsigned char *)malloc(tilewidth * tileheight *
                                         samples_per_pixel);
          ok = TIFFReadRGBATile(tifin, column * tilewidth, row * tileheight,
                                (uint32_t *)data) == 1;

          vswap = 1;
        }
        if (!ok) {
          mg_snprintf(error, sizeof(error), "could not read tile");
          cbError(uri);
        }
        if (outformat == JPG && useSTB == false) {
          emitJPEG(c, tilewidth, tileheight, samples_per_pixel, vswap, data);

          mg_printf(c,
                    "HTTP/1.1 200 OK\r\n"
                    "Content-Type: image/jpeg;\r\n"
                    "Access-Control-Allow-Origin:*\r\n"
                    "Referer:no-referer\r\n"
                    "Content-Length: %d\r\n\r\n",
                    mem_size);
          mg_send(c, mem, mem_size);
          c->is_resp = 0;
          MG_VERBOSE(("     served %d bytes in %d ms", (int)mem_size,
                   +(mg_millis() - starttime)));
          return;
        } else {
          // TIFFReadRGBATile returns upside-down data...
          uint32_t *top = (uint32_t *)data;
          uint32_t *bottom =
              (uint32_t *)(data + (tileheight - 1) * tilewidth * 4);
          for (unsigned int yy = 0; yy < tileheight / 2; ++yy) {
            for (unsigned int xx = 0; xx < tilewidth; ++xx) {
              uint32_t temp = top[xx];
              top[xx] = bottom[xx];
              bottom[xx] = temp;
            }
            top += tilewidth;
            bottom -= tilewidth;
          }
          if (outformat == JPG) {
            mg_printf(c,
                      "HTTP/1.1 200 OK\r\n"
                      "Content-Type: image/jpeg; "
                      "Access-Control-Allow-Origin:*\r\n"
                      "Referer:no-referer\r\n"
                      "Content-Length:         \r\n\r\n"); // placeholder
            int off = c->send.len;
            khufu_context context = {c};
            stbi_write_jpg_to_func(khufu_write, &context, tilewidth, tileheight,
                                   4, data, jpeg_quality);
            // fill placeholder for size
            char tmp[10];
            size_t n = mg_snprintf(tmp, sizeof(tmp), "%lu",
                                   (unsigned long)(c->send.len - off));
            if (n > sizeof(tmp))
              n = 0;
            memcpy(c->send.buf + off - 12, tmp, n); // Set content length
            c->is_resp = 0;                         // Mark response end
          } else {
            mg_printf(c,
                      "HTTP/1.1 200 OK\r\n"
                      "Content-Type: image/png; "
                      "Access-Control-Allow-Origin:*\r\n"
                      "Referer:no-referer\r\n"
                      "Content-Length:         \r\n\r\n"); // placeholder
            int off = c->send.len;
            khufu_context context = {c};
            stbi_write_png_to_func(khufu_write, &context, tilewidth, tileheight,
                                   4, data, tilewidth * 4);
            // fill placeholder for size
            char tmp[10];
            size_t n = mg_snprintf(tmp, sizeof(tmp), "%lu",
                                   (unsigned long)(c->send.len - off));
            if (n > sizeof(tmp))
              n = 0;
            memcpy(c->send.buf + off - 12, tmp, n); // Set content length
            c->is_resp = 0;                         // Mark response end
          }
        }
        // free(data);
      } else {
          MG_INFO(("%M http %.*s", mg_print_ip, c->rem, hm->uri.len, hm->uri.buf));  
        const struct mg_http_serve_opts optsroot = {.root_dir = s_root_folder,
                                                    .fs = &filtered_fs};
        mg_http_serve_dir(c, hm, &optsroot);
      }
    }
  }
}

  static void usage(const char *prog) {
    fprintf(stdout,
            "Khufu tile server version : v%s\n"
            "Usage: %s OPTIONS\n"
            "  -d FOLDER - web folder, default: .\n"
            "  -f FOLDER - folder with TIFF images, default: .\n"
            "  -h [ADDR]   - listening address, default: '%s'\n"
            "  -p [PORT]   - listening port, default: '%d'\n"
            "  -v LEVEL  - log level, one of "
            "NONE|ERROR|INFO(default)|DEBUG|VERBOSE\n",
            KHUFU_VERSION, prog, s_listening_address, s_listening_port);
    exit(EXIT_FAILURE);
  }

  int main(int argc, char *argv[]) {
    struct mg_mgr mgr;
    struct mg_connection *c;
    int i;
    char *log_level = NULL;

    filtered_fs = mg_fs_posix;
    filtered_fs.ls = filtered_list;

    // Parse command-line flags
    for (i = 1; i < argc; i++) {
      if (strcmp(argv[i], "-d") == 0) {
        strcpy(s_root_folder, argv[++i]);
      } else if (strcmp(argv[i], "-") == 0) {
        s_listening_address = argv[++i];
      } else if (strcmp(argv[i], "-p") == 0) {
        s_listening_port = atoi(argv[++i]);
      } else if (strcmp(argv[i], "-v") == 0) {
        log_level = argv[++i];
      } else if (strcmp(argv[i], "-f") == 0) {
        strcpy(s_image_folder, argv[++i]);
      } else {
        usage(argv[0]);
      }
      // convert debug level to Mongoose log level
      // TODO: simple hash
      if (log_level == NULL) {
        s_log_level = MG_LL_INFO;
      } else {
        if (strcmp(log_level, "NONE") == 0) {
          s_log_level = MG_LL_NONE;
        } else if (strcmp(log_level, "ERROR") == 0) {
          s_log_level = MG_LL_ERROR;
        } else if (strcmp(log_level, "INFO") == 0) {
          s_log_level = MG_LL_INFO;
        } else if (strcmp(log_level, "DEBUG") == 0) {
          s_log_level = MG_LL_DEBUG;
        } else if (strcmp(log_level, "VERBOSE") == 0) {
          s_log_level = MG_LL_VERBOSE;
        } else {
          fprintf(stderr, "Unknown log level: %s\n", log_level);
          usage(argv[0]);
        }
      }
      const char *external_port = getenv("EXTERNALPORT");
      if (external_port) {
        s_listening_port_external = atoi(external_port);
      } else {
        s_listening_port_external = s_listening_port;
      }
    }

    //  TIFFSetErrorHandler(NULL);
    //   TIFFSetErrorHandlerExt(NULL);
    TIFFSetWarningHandler(NULL);
    TIFFSetWarningHandlerExt(NULL);

    // Initialise stuff
    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);
    
    mg_mgr_init(&mgr);
mg_log_set(s_log_level);
    char url[100];
    mg_snprintf(url, sizeof(url), "http://%s:%d", s_listening_address,
                s_listening_port);
    if ((c = mg_http_listen(&mgr, url, cb_khufu, &mgr)) == NULL) {
      MG_ERROR(("Cannot listen on %s", url));
      exit(EXIT_FAILURE);
    }

    // Start infinite event loop
    MG_INFO(("Khufu tile and web server version : v%s", KHUFU_VERSION));
    MG_INFO(("Mongoose version          : v%s", MG_VERSION));
    MG_INFO(("Listening on              : %s", url));
    MG_INFO(("Serving http from folder : %s", s_root_folder));
    MG_INFO(("Serving tiles from folder : %s", s_image_folder));
    while (s_signo == 0)
      mg_mgr_poll(&mgr, 1000);
    TIFFClose(cache.tifin);
    mg_mgr_free(&mgr);
    MG_INFO(("Exiting on signal %d", s_signo));
    return 0;
  }