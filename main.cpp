#include <dirent.h>
#include <ctype.h>
#include <errno.h>
#include <getopt.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#ifdef _WIN32
#include <direct.h>
#include <windows.h>
#endif

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

#define SAMPLE_RATE 22050
#define WINDOW_SIZE 2048
#define PI 3.14159265358979323846

typedef struct {
    uint8_t r;
    uint8_t g;
    uint8_t b;
} Color;

typedef enum {
    COLOR_RAINBOW,
    COLOR_FIRE,
    COLOR_OCEAN,
    COLOR_PURPLE,
    COLOR_NEON,
    COLOR_MONOCHROME,
    COLOR_SUNSET,
    COLOR_FOREST,
    COLOR_ICE,
    COLOR_LAVA,
    COLOR_RETRO,
    COLOR_COSMIC,
    COLOR_PASTEL,
    COLOR_MATRIX,
    COLOR_WHITE
} ColorScheme;

typedef enum {
    VIS_BARS,
    VIS_CIRCULAR,
    VIS_WAVE,
    VIS_RADIAL,
    VIS_LINE,
    VIS_DOTS,
    VIS_MIRROR,
    VIS_SPIRAL
} VisType;

typedef enum {
    BG_GREEN,
    BG_BLUE,
    BG_MAGENTA,
    BG_BLACK,
    BG_WHITE,
    BG_GRAY
} BgColor;

typedef enum {
    PROCESS_FAST,
    PROCESS_PARALLEL
} ProcessType;

typedef struct {
    char *input_file;
    char *output_file;
    int fps;
    double duration;
    int bar_count;
    ColorScheme color_scheme;
    VisType vis_type;
    BgColor bg_color;
    int width;
    int height;
    ProcessType process_type;
} Config;

typedef struct {
    int width;
    int height;
    uint8_t *pixels;
} Image;

typedef struct {
    Config config;
    double *audio_data;
    size_t audio_len;
    double duration_secs;
    size_t total_frames;
    double *spectrum_data;
    int *bar_positions;
    int bar_width;
    int *freq_start_bins;
    int *freq_end_bins;
    char temp_dir[PATH_MAX];
} Visualizer;

typedef struct {
    Visualizer *viz;
    atomic_size_t *next_frame;
    atomic_size_t *completed;
    atomic_int *error_flag;
    const char *frame_dir;
    size_t report_step;
    double progress_start;
    double progress_end;
} WorkerCtx;

static double clamp01(double v) {
    if (v < 0.0) {
        return 0.0;
    }
    if (v > 1.0) {
        return 1.0;
    }
    return v;
}

static double clamp_percent(double percent) {
    if (percent < 0.0) {
        return 0.0;
    }

    if (percent > 100.0) {
        return 100.0;
    }

    return percent;
}

static size_t progress_report_step(size_t total_frames, size_t target_updates) {
    size_t step;

    if (total_frames == 0 || target_updates == 0) {
        return 1;
    }

    step = (total_frames + target_updates - 1) / target_updates;

    if (step == 0) {
        return 1;
    }

    return step;
}

static double map_stage_progress(double stage_fraction, double start_percent, double end_percent) {
    double bounded_stage = clamp01(stage_fraction);
    return clamp_percent(start_percent + (end_percent - start_percent) * bounded_stage);
}

static size_t progress_frame_index(size_t total_frames, double percent) {
    double bounded_percent = clamp_percent(percent);
    size_t frame_idx;

    if (total_frames == 0) {
        return 0;
    }

    frame_idx = (size_t)llround((bounded_percent / 100.0) * (double)total_frames);

    if (bounded_percent > 0.0 && frame_idx == 0) {
        frame_idx = 1;
    }

    if (frame_idx > total_frames) {
        frame_idx = total_frames;
    }

    return frame_idx;
}

static void emit_progress_line(
    const char *label,
    size_t total_frames,
    double percent,
    int *last_percent_tenths,
    bool force
) {
    double bounded_percent = clamp_percent(percent);
    int percent_tenths = (int)llround(bounded_percent * 10.0);
    size_t frame_idx = progress_frame_index(total_frames, bounded_percent);

    if (last_percent_tenths != NULL) {
        if (!force && percent_tenths <= *last_percent_tenths) {
            return;
        }

        *last_percent_tenths = percent_tenths;
    }

    printf("%s frame %zu/%zu (%.1f%%)\n", label, frame_idx, total_frames, bounded_percent);
    fflush(stdout);
}

static Color rgb(uint8_t r, uint8_t g, uint8_t b) {
    Color c;
    c.r = r;
    c.g = g;
    c.b = b;
    return c;
}

static void free_config(Config *cfg) {
    if (cfg == NULL) {
        return;
    }
    free(cfg->input_file);
    free(cfg->output_file);
    cfg->input_file = NULL;
    cfg->output_file = NULL;
}

static void free_visualizer(Visualizer *viz) {
    if (viz == NULL) {
        return;
    }
    free(viz->audio_data);
    free(viz->spectrum_data);
    free(viz->bar_positions);
    free(viz->freq_start_bins);
    free(viz->freq_end_bins);
    viz->audio_data = NULL;
    viz->spectrum_data = NULL;
    viz->bar_positions = NULL;
    viz->freq_start_bins = NULL;
    viz->freq_end_bins = NULL;
}

static char *xstrdup(const char *s) {
    size_t n;
    char *p;
    if (s == NULL) {
        return NULL;
    }
    n = strlen(s) + 1;
    p = (char *)malloc(n);
    if (p == NULL) {
        return NULL;
    }
    memcpy(p, s, n);
    return p;
}

static char *shell_escape(const char *s) {
    size_t i;
    size_t len;
    size_t pos;
    char *out;

    if (s == NULL) {
        return NULL;
    }

    len = 2;
    for (i = 0; s[i] != '\0'; i++) {
        if (s[i] == '\'') {
            len += 4;
        } else {
            len += 1;
        }
    }

    out = (char *)malloc(len + 1);
    if (out == NULL) {
        return NULL;
    }

    pos = 0;
    out[pos++] = '\'';
    for (i = 0; s[i] != '\0'; i++) {
        if (s[i] == '\'') {
            out[pos++] = '\'';
            out[pos++] = '\\';
            out[pos++] = '\'';
            out[pos++] = '\'';
        } else {
            out[pos++] = s[i];
        }
    }
    out[pos++] = '\'';
    out[pos] = '\0';
    return out;
}

static bool file_exists(const char *path) {
    struct stat st;
    if (path == NULL) {
        return false;
    }
    return stat(path, &st) == 0;
}

static bool parse_int(const char *s, int *out) {
    char *end = NULL;
    long v;
    if (s == NULL || out == NULL) {
        return false;
    }
    errno = 0;
    v = strtol(s, &end, 10);
    if (errno != 0 || end == s || *end != '\0') {
        return false;
    }
    if (v < -2147483647L - 1L || v > 2147483647L) {
        return false;
    }
    *out = (int)v;
    return true;
}

static bool parse_double(const char *s, double *out) {
    char *end = NULL;
    double v;
    if (s == NULL || out == NULL) {
        return false;
    }
    errno = 0;
    v = strtod(s, &end);
    if (errno != 0 || end == s) {
        return false;
    }
    while (*end != '\0' && isspace((unsigned char)*end)) {
        end++;
    }
    if (*end != '\0') {
        return false;
    }
    *out = v;
    return true;
}

static bool parse_color_scheme(const char *s, ColorScheme *out) {
    if (strcmp(s, "rainbow") == 0) {
        *out = COLOR_RAINBOW;
    } else if (strcmp(s, "fire") == 0) {
        *out = COLOR_FIRE;
    } else if (strcmp(s, "ocean") == 0) {
        *out = COLOR_OCEAN;
    } else if (strcmp(s, "purple") == 0) {
        *out = COLOR_PURPLE;
    } else if (strcmp(s, "neon") == 0) {
        *out = COLOR_NEON;
    } else if (strcmp(s, "monochrome") == 0) {
        *out = COLOR_MONOCHROME;
    } else if (strcmp(s, "sunset") == 0) {
        *out = COLOR_SUNSET;
    } else if (strcmp(s, "forest") == 0) {
        *out = COLOR_FOREST;
    } else if (strcmp(s, "ice") == 0) {
        *out = COLOR_ICE;
    } else if (strcmp(s, "lava") == 0) {
        *out = COLOR_LAVA;
    } else if (strcmp(s, "retro") == 0) {
        *out = COLOR_RETRO;
    } else if (strcmp(s, "cosmic") == 0) {
        *out = COLOR_COSMIC;
    } else if (strcmp(s, "pastel") == 0) {
        *out = COLOR_PASTEL;
    } else if (strcmp(s, "matrix") == 0) {
        *out = COLOR_MATRIX;
    } else if (strcmp(s, "white") == 0) {
        *out = COLOR_WHITE;
    } else {
        return false;
    }
    return true;
}

static bool parse_vis_type(const char *s, VisType *out) {
    if (strcmp(s, "bars") == 0) {
        *out = VIS_BARS;
    } else if (strcmp(s, "circular") == 0) {
        *out = VIS_CIRCULAR;
    } else if (strcmp(s, "wave") == 0) {
        *out = VIS_WAVE;
    } else if (strcmp(s, "radial") == 0) {
        *out = VIS_RADIAL;
    } else if (strcmp(s, "line") == 0) {
        *out = VIS_LINE;
    } else if (strcmp(s, "dots") == 0) {
        *out = VIS_DOTS;
    } else if (strcmp(s, "mirror") == 0) {
        *out = VIS_MIRROR;
    } else if (strcmp(s, "spiral") == 0) {
        *out = VIS_SPIRAL;
    } else {
        return false;
    }
    return true;
}

static bool parse_bg_color(const char *s, BgColor *out) {
    if (strcmp(s, "green") == 0) {
        *out = BG_GREEN;
    } else if (strcmp(s, "blue") == 0) {
        *out = BG_BLUE;
    } else if (strcmp(s, "magenta") == 0) {
        *out = BG_MAGENTA;
    } else if (strcmp(s, "black") == 0) {
        *out = BG_BLACK;
    } else if (strcmp(s, "white") == 0) {
        *out = BG_WHITE;
    } else if (strcmp(s, "gray") == 0) {
        *out = BG_GRAY;
    } else {
        return false;
    }
    return true;
}

static bool parse_process_type(const char *s, ProcessType *out) {
    if (strcmp(s, "fast") == 0) {
        *out = PROCESS_FAST;
    } else if (strcmp(s, "parallel") == 0) {
        *out = PROCESS_PARALLEL;
    } else {
        return false;
    }
    return true;
}

static void print_usage(const char *prog) {
    fprintf(
        stderr,
        "Usage: %s <input_audio> [options]\n"
        "Options:\n"
        "  -o <file>           Output video file (default spectrum_video.mp4)\n"
        "  -f <fps>            FPS (default 30)\n"
        "  -d <seconds>        Duration (default 0, full audio)\n"
        "  -b <bars>           Number of bars (default 32)\n"
        "  -c <scheme>         Color scheme\n"
        "  -t <type>           Visualization type\n"
        "  --bg <color>        Background color\n"
        "  -w <pixels>         Width (default 1280)\n"
        "  -H, --height <pix>  Height (default 720)\n"
        "  --method <type>     fast|parallel (default parallel)\n",
        prog
    );
}

static bool parse_args(int argc, char **argv, Config *cfg) {
    int opt;
    int option_index = 0;

    static struct option long_options[] = {
        {"bg", required_argument, NULL, 1000},
        {"height", required_argument, NULL, 'H'},
        {"method", required_argument, NULL, 1001},
        {0, 0, 0, 0}
    };

    cfg->input_file = NULL;
    cfg->output_file = xstrdup("spectrum_video.mp4");
    cfg->fps = 30;
    cfg->duration = 0.0;
    cfg->bar_count = 32;
    cfg->color_scheme = COLOR_RAINBOW;
    cfg->vis_type = VIS_BARS;
    cfg->bg_color = BG_GREEN;
    cfg->width = 1280;
    cfg->height = 720;
    cfg->process_type = PROCESS_PARALLEL;

    if (cfg->output_file == NULL) {
        fprintf(stderr, "out of memory\n");
        return false;
    }

    while ((opt = getopt_long(argc, argv, "o:f:d:b:c:t:w:H:", long_options, &option_index)) !=
           -1) {
        switch (opt) {
            case 'o':
                free(cfg->output_file);
                cfg->output_file = xstrdup(optarg);
                if (cfg->output_file == NULL) {
                    fprintf(stderr, "out of memory\n");
                    return false;
                }
                break;
            case 'f':
                if (!parse_int(optarg, &cfg->fps)) {
                    fprintf(stderr, "invalid fps: %s\n", optarg);
                    return false;
                }
                break;
            case 'd':
                if (!parse_double(optarg, &cfg->duration)) {
                    fprintf(stderr, "invalid duration: %s\n", optarg);
                    return false;
                }
                break;
            case 'b':
                if (!parse_int(optarg, &cfg->bar_count)) {
                    fprintf(stderr, "invalid bar count: %s\n", optarg);
                    return false;
                }
                break;
            case 'c':
                if (!parse_color_scheme(optarg, &cfg->color_scheme)) {
                    fprintf(stderr, "invalid color scheme: %s\n", optarg);
                    return false;
                }
                break;
            case 't':
                if (!parse_vis_type(optarg, &cfg->vis_type)) {
                    fprintf(stderr, "invalid visualization type: %s\n", optarg);
                    return false;
                }
                break;
            case 'w':
                if (!parse_int(optarg, &cfg->width)) {
                    fprintf(stderr, "invalid width: %s\n", optarg);
                    return false;
                }
                break;
            case 'H':
                if (!parse_int(optarg, &cfg->height)) {
                    fprintf(stderr, "invalid height: %s\n", optarg);
                    return false;
                }
                break;
            case 1000:
                if (!parse_bg_color(optarg, &cfg->bg_color)) {
                    fprintf(stderr, "invalid background color: %s\n", optarg);
                    return false;
                }
                break;
            case 1001:
                if (!parse_process_type(optarg, &cfg->process_type)) {
                    fprintf(stderr, "invalid process type: %s\n", optarg);
                    return false;
                }
                break;
            default:
                print_usage(argv[0]);
                return false;
        }
    }

    if (optind >= argc) {
        print_usage(argv[0]);
        return false;
    }

    cfg->input_file = xstrdup(argv[optind]);
    if (cfg->input_file == NULL) {
        fprintf(stderr, "out of memory\n");
        return false;
    }

    if (!file_exists(cfg->input_file)) {
        fprintf(stderr, "input file not found: %s\n", cfg->input_file);
        return false;
    }

    if (cfg->fps <= 0 || cfg->fps > 120) {
        fprintf(stderr, "FPS must be between 1 and 120\n");
        return false;
    }
    if (cfg->duration < 0.0) {
        fprintf(stderr, "duration cannot be negative\n");
        return false;
    }
    if (cfg->bar_count < 8 || cfg->bar_count > 256) {
        fprintf(stderr, "bar count must be between 8 and 256\n");
        return false;
    }
    if (cfg->width < 320 || cfg->height < 240) {
        fprintf(stderr, "minimum resolution is 320x240\n");
        return false;
    }
    if (cfg->width > 7680 || cfg->height > 4320) {
        fprintf(stderr, "maximum resolution is 7680x4320\n");
        return false;
    }

    return true;
}

static Color bg_to_color(BgColor bg) {
    switch (bg) {
        case BG_GREEN:
            return rgb(0, 255, 0);
        case BG_BLUE:
            return rgb(0, 0, 255);
        case BG_MAGENTA:
            return rgb(255, 0, 255);
        case BG_BLACK:
            return rgb(0, 0, 0);
        case BG_WHITE:
            return rgb(255, 255, 255);
        case BG_GRAY:
            return rgb(128, 128, 128);
        default:
            return rgb(0, 0, 0);
    }
}

static Color hsv_to_rgb(double h, double s, double v) {
    double c = v * s;
    double x = c * (1.0 - fabs(fmod(h * 6.0, 2.0) - 1.0));
    double m = v - c;
    double r, g, b;
    int region = (int)(h * 6.0);

    switch (region) {
        case 0:
            r = c;
            g = x;
            b = 0.0;
            break;
        case 1:
            r = x;
            g = c;
            b = 0.0;
            break;
        case 2:
            r = 0.0;
            g = c;
            b = x;
            break;
        case 3:
            r = 0.0;
            g = x;
            b = c;
            break;
        case 4:
            r = x;
            g = 0.0;
            b = c;
            break;
        default:
            r = c;
            g = 0.0;
            b = x;
            break;
    }

    return rgb(
        (uint8_t)((r + m) * 255.0),
        (uint8_t)((g + m) * 255.0),
        (uint8_t)((b + m) * 255.0)
    );
}

static Color get_rainbow_color(double magnitude) {
    double h = (1.0 - magnitude) * 120.0 / 360.0;
    double s = 1.0;
    double v = 0.8 + magnitude * 0.2;
    return hsv_to_rgb(h, s, v);
}

static Color get_fire_color(double magnitude) {
    if (magnitude < 0.2) {
        double t = magnitude / 0.2;
        return rgb((uint8_t)(180.0 + t * 75.0), 0, 0);
    }
    if (magnitude < 0.4) {
        double t = (magnitude - 0.2) / 0.2;
        return rgb(255, (uint8_t)(t * 100.0), 0);
    }
    if (magnitude < 0.6) {
        double t = (magnitude - 0.4) / 0.2;
        return rgb(255, (uint8_t)(100.0 + t * 80.0), 0);
    }
    if (magnitude < 0.8) {
        double t = (magnitude - 0.6) / 0.2;
        return rgb(255, (uint8_t)(180.0 + t * 75.0), 0);
    }
    {
        double t = (magnitude - 0.8) / 0.2;
        return rgb((uint8_t)(255.0 - t * 55.0), 255, (uint8_t)(t * 50.0));
    }
}

static Color get_ocean_color(double magnitude) {
    return rgb(0, (uint8_t)(magnitude * 200.0), (uint8_t)(150.0 + magnitude * 105.0));
}

static Color get_purple_color(double magnitude) {
    return rgb((uint8_t)(180.0 + magnitude * 75.0), 0, (uint8_t)(255.0 - magnitude * 50.0));
}

static Color get_neon_color(double magnitude) {
    if (magnitude < 0.2) {
        double t = magnitude / 0.2;
        return rgb(0, (uint8_t)(255.0 - t * 155.0), 255);
    }
    if (magnitude < 0.4) {
        double t = (magnitude - 0.2) / 0.2;
        return rgb((uint8_t)(t * 255.0), (uint8_t)(100.0 - t * 100.0), 255);
    }
    if (magnitude < 0.6) {
        double t = (magnitude - 0.4) / 0.2;
        return rgb(255, (uint8_t)(t * 100.0), (uint8_t)(255.0 - t * 55.0));
    }
    if (magnitude < 0.8) {
        double t = (magnitude - 0.6) / 0.2;
        return rgb(
            (uint8_t)(255.0 - t * 255.0),
            (uint8_t)(100.0 + t * 155.0),
            (uint8_t)(200.0 - t * 200.0)
        );
    }
    {
        double t = (magnitude - 0.8) / 0.2;
        return rgb(0, 255, (uint8_t)(t * 255.0));
    }
}

static Color get_monochrome_color(double magnitude) {
    uint8_t v = (uint8_t)(50.0 + magnitude * 205.0);
    return rgb(v, v, v);
}

static Color get_sunset_color(double magnitude) {
    if (magnitude < 0.25) {
        double t = magnitude / 0.25;
        return rgb((uint8_t)(75.0 + t * 105.0), (uint8_t)(t * 50.0), (uint8_t)(130.0 - t * 30.0));
    }
    if (magnitude < 0.5) {
        double t = (magnitude - 0.25) / 0.25;
        return rgb(
            (uint8_t)(180.0 + t * 75.0),
            (uint8_t)(50.0 + t * 70.0),
            (uint8_t)(100.0 - t * 70.0)
        );
    }
    if (magnitude < 0.75) {
        double t = (magnitude - 0.5) / 0.25;
        return rgb(255, (uint8_t)(120.0 + t * 60.0), (uint8_t)(30.0 - t * 30.0));
    }
    {
        double t = (magnitude - 0.75) / 0.25;
        return rgb(255, (uint8_t)(180.0 + t * 40.0), (uint8_t)(t * 50.0));
    }
}

static Color get_forest_color(double magnitude) {
    return rgb((uint8_t)(magnitude * 150.0), (uint8_t)(100.0 + magnitude * 155.0), 0);
}

static Color get_ice_color(double magnitude) {
    if (magnitude < 0.25) {
        double t = magnitude / 0.25;
        return rgb((uint8_t)(255.0 - t * 55.0), (uint8_t)(255.0 - t * 35.0), 255);
    }
    if (magnitude < 0.5) {
        double t = (magnitude - 0.25) / 0.25;
        return rgb((uint8_t)(200.0 - t * 100.0), (uint8_t)(220.0 - t * 20.0), 255);
    }
    if (magnitude < 0.75) {
        double t = (magnitude - 0.5) / 0.25;
        return rgb((uint8_t)(100.0 - t * 100.0), (uint8_t)(200.0 - t * 100.0), 255);
    }
    {
        double t = (magnitude - 0.75) / 0.25;
        return rgb(0, (uint8_t)(100.0 - t * 50.0), (uint8_t)(255.0 - t * 55.0));
    }
}

static Color get_lava_color(double magnitude) {
    if (magnitude < 0.15) {
        double t = magnitude / 0.15;
        return rgb((uint8_t)(t * 100.0), 0, 0);
    }
    if (magnitude < 0.3) {
        double t = (magnitude - 0.15) / 0.15;
        return rgb((uint8_t)(100.0 + t * 155.0), 0, 0);
    }
    if (magnitude < 0.5) {
        double t = (magnitude - 0.3) / 0.2;
        return rgb(255, (uint8_t)(t * 140.0), 0);
    }
    if (magnitude < 0.7) {
        double t = (magnitude - 0.5) / 0.2;
        return rgb(255, (uint8_t)(140.0 + t * 115.0), (uint8_t)(t * 20.0));
    }
    {
        double t = (magnitude - 0.7) / 0.3;
        return rgb(255, 255, (uint8_t)(20.0 + t * 235.0));
    }
}

static Color get_retro_color(double magnitude) {
    if (magnitude < 0.25) {
        double t = magnitude / 0.25;
        return rgb((uint8_t)(128.0 + t * 127.0), 0, (uint8_t)(255.0 - t * 127.0));
    }
    if (magnitude < 0.5) {
        double t = (magnitude - 0.25) / 0.25;
        return rgb(255, (uint8_t)(t * 128.0), (uint8_t)(128.0 + t * 127.0));
    }
    if (magnitude < 0.75) {
        double t = (magnitude - 0.5) / 0.25;
        return rgb((uint8_t)(255.0 - t * 255.0), (uint8_t)(128.0 + t * 127.0), 255);
    }
    {
        double t = (magnitude - 0.75) / 0.25;
        return rgb((uint8_t)(t * 255.0), 255, (uint8_t)(255.0 - t * 255.0));
    }
}

static Color get_cosmic_color(double magnitude) {
    if (magnitude < 0.3) {
        double t = magnitude / 0.3;
        return rgb((uint8_t)(40.0 - t * 40.0), (uint8_t)(t * 100.0), (uint8_t)(80.0 + t * 175.0));
    }
    if (magnitude < 0.6) {
        double t = (magnitude - 0.3) / 0.3;
        return rgb(
            (uint8_t)(t * 64.0),
            (uint8_t)(100.0 + t * 155.0),
            (uint8_t)(255.0 - t * 127.0)
        );
    }
    {
        double t = (magnitude - 0.6) / 0.4;
        return rgb(
            (uint8_t)(64.0 + t * 191.0),
            (uint8_t)(255.0 - t * 155.0),
            (uint8_t)(128.0 + t * 127.0)
        );
    }
}

static Color get_pastel_color(double magnitude) {
    double h = magnitude * 0.8;
    double s = 0.4 + magnitude * 0.2;
    double v = 0.85 + magnitude * 0.15;
    return hsv_to_rgb(h, s, v);
}

static Color get_matrix_color(double magnitude) {
    if (magnitude < 0.1) {
        return rgb(0, (uint8_t)(magnitude * 10.0 * 50.0), 0);
    }
    return rgb(
        (uint8_t)(magnitude * magnitude * 100.0),
        (uint8_t)(50.0 + magnitude * 205.0),
        0
    );
}

static Color get_color(ColorScheme scheme, double magnitude) {
    switch (scheme) {
        case COLOR_RAINBOW:
            return get_rainbow_color(magnitude);
        case COLOR_FIRE:
            return get_fire_color(magnitude);
        case COLOR_OCEAN:
            return get_ocean_color(magnitude);
        case COLOR_PURPLE:
            return get_purple_color(magnitude);
        case COLOR_NEON:
            return get_neon_color(magnitude);
        case COLOR_MONOCHROME:
            return get_monochrome_color(magnitude);
        case COLOR_SUNSET:
            return get_sunset_color(magnitude);
        case COLOR_FOREST:
            return get_forest_color(magnitude);
        case COLOR_ICE:
            return get_ice_color(magnitude);
        case COLOR_LAVA:
            return get_lava_color(magnitude);
        case COLOR_RETRO:
            return get_retro_color(magnitude);
        case COLOR_COSMIC:
            return get_cosmic_color(magnitude);
        case COLOR_PASTEL:
            return get_pastel_color(magnitude);
        case COLOR_MATRIX:
            return get_matrix_color(magnitude);
        case COLOR_WHITE:
            return rgb(255, 255, 255);
        default:
            return rgb(255, 255, 255);
    }
}

static bool image_create(Image *img, int width, int height, Color bg) {
    size_t total;
    size_t i;

    img->width = width;
    img->height = height;

    total = (size_t)width * (size_t)height * 3;
    img->pixels = (uint8_t *)malloc(total);
    if (img->pixels == NULL) {
        return false;
    }

    for (i = 0; i < (size_t)width * (size_t)height; i++) {
        size_t idx = i * 3;
        img->pixels[idx] = bg.r;
        img->pixels[idx + 1] = bg.g;
        img->pixels[idx + 2] = bg.b;
    }

    return true;
}

static void image_destroy(Image *img) {
    free(img->pixels);
    img->pixels = NULL;
}

static void set_pixel(Image *img, int x, int y, Color c) {
    size_t idx;
    if (x < 0 || y < 0 || x >= img->width || y >= img->height) {
        return;
    }
    idx = ((size_t)y * (size_t)img->width + (size_t)x) * 3;
    img->pixels[idx] = c.r;
    img->pixels[idx + 1] = c.g;
    img->pixels[idx + 2] = c.b;
}

static void draw_rect(Image *img, double x, double y, double w, double h, Color c) {
    int x0, y0, x1, y1;
    int yy, xx;

    if (w <= 0.0 || h <= 0.0) {
        return;
    }

    x0 = (int)floor(x);
    y0 = (int)floor(y);
    x1 = (int)ceil(x + w);
    y1 = (int)ceil(y + h);

    if (x0 < 0) {
        x0 = 0;
    }
    if (y0 < 0) {
        y0 = 0;
    }
    if (x1 > img->width) {
        x1 = img->width;
    }
    if (y1 > img->height) {
        y1 = img->height;
    }

    if (x1 <= x0 || y1 <= y0) {
        return;
    }

    for (yy = y0; yy < y1; yy++) {
        for (xx = x0; xx < x1; xx++) {
            set_pixel(img, xx, yy, c);
        }
    }
}

static void draw_line_basic(Image *img, double x1, double y1, double x2, double y2, Color c) {
    double dx = x2 - x1;
    double dy = y2 - y1;
    double steps_d = fabs(dx) > fabs(dy) ? fabs(dx) : fabs(dy);
    int steps = (int)steps_d;
    int i;

    if (steps <= 0) {
        set_pixel(img, (int)lround(x1), (int)lround(y1), c);
        return;
    }

    for (i = 0; i <= steps; i++) {
        double t = (double)i / (double)steps;
        double x = x1 + dx * t;
        double y = y1 + dy * t;
        set_pixel(img, (int)lround(x), (int)lround(y), c);
    }
}

static void draw_thick_line(
    Image *img,
    double x1,
    double y1,
    double x2,
    double y2,
    double thickness,
    Color c
) {
    double dx = x2 - x1;
    double dy = y2 - y1;
    double len = sqrt(dx * dx + dy * dy);
    double ux;
    double uy;
    double half;
    int steps;
    int off;

    if (len <= 1e-9) {
        int radius = (int)fmax(1.0, thickness / 2.0);
        int yy, xx;
        for (yy = -radius; yy <= radius; yy++) {
            for (xx = -radius; xx <= radius; xx++) {
                if (xx * xx + yy * yy <= radius * radius) {
                    set_pixel(img, (int)x1 + xx, (int)y1 + yy, c);
                }
            }
        }
        return;
    }

    ux = -dy / len;
    uy = dx / len;
    half = fmax(thickness / 2.0, 1.0);
    steps = (int)ceil(half);

    for (off = -steps; off <= steps; off++) {
        double o = (double)off;
        draw_line_basic(img, x1 + ux * o, y1 + uy * o, x2 + ux * o, y2 + uy * o, c);
    }
}

static void draw_filled_circle(Image *img, int cx, int cy, int radius, Color c) {
    int y;
    int r2;

    if (radius <= 0) {
        return;
    }

    r2 = radius * radius;
    for (y = -radius; y <= radius; y++) {
        int x;
        int y2 = y * y;
        for (x = -radius; x <= radius; x++) {
            if (x * x + y2 <= r2) {
                set_pixel(img, cx + x, cy + y, c);
            }
        }
    }
}

static bool write_ppm(const char *filename, const Image *img) {
    FILE *fp = fopen(filename, "wb");
    size_t bytes;
    if (fp == NULL) {
        return false;
    }

    fprintf(fp, "P6\n%d %d\n255\n", img->width, img->height);
    bytes = fwrite(img->pixels, 1, (size_t)img->width * (size_t)img->height * 3, fp);
    fclose(fp);

    return bytes == (size_t)img->width * (size_t)img->height * 3;
}

static bool remove_temp_dir(const char *dir_path) {
    DIR *dir;
    struct dirent *entry;
    bool ok = true;

    dir = opendir(dir_path);
    if (dir == NULL) {
        return false;
    }

    while ((entry = readdir(dir)) != NULL) {
        char path[PATH_MAX];
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
            continue;
        }

        if (snprintf(path, sizeof(path), "%s/%s", dir_path, entry->d_name) >= (int)sizeof(path)) {
            ok = false;
            continue;
        }

        if (unlink(path) != 0) {
            ok = false;
        }
    }

    closedir(dir);
    if (rmdir(dir_path) != 0) {
        ok = false;
    }

    return ok;
}

static bool check_tool_exists(const char *tool) {
    char cmd[256];
    int rc;
    if (snprintf(cmd, sizeof(cmd), "command -v %s >/dev/null 2>&1", tool) >= (int)sizeof(cmd)) {
        return false;
    }
    rc = system(cmd);
    return rc == 0;
}

static bool run_command(const char *cmd) {
    int rc = system(cmd);
    return rc == 0;
}

static int get_cpu_count(void) {
#ifdef _WIN32
    SYSTEM_INFO sysinfo;
    GetSystemInfo(&sysinfo);
    if (sysinfo.dwNumberOfProcessors == 0) {
        return 4;
    }
    return (int)sysinfo.dwNumberOfProcessors;
#else
    long cpu = sysconf(_SC_NPROCESSORS_ONLN);
    if (cpu < 1) {
        return 4;
    }
    return (int)cpu;
#endif
}

static bool create_temp_dir(char *out, size_t out_size) {
#ifdef _WIN32
    char base[MAX_PATH];
    DWORD n = GetTempPathA((DWORD)sizeof(base), base);
    if (n == 0 || n >= sizeof(base)) {
        return false;
    }

    for (int attempt = 0; attempt < 100; attempt++) {
        unsigned v = (unsigned)GetTickCount64() ^ (unsigned)attempt ^ (unsigned)rand();
        int wrote = snprintf(out, out_size, "%saudio_spectrum_frames_%08x", base, v);
        if (wrote < 0 || (size_t)wrote >= out_size) {
            return false;
        }
        if (_mkdir(out) == 0) {
            return true;
        }
        if (errno != EEXIST) {
            return false;
        }
    }
    return false;
#else
    if (snprintf(out, out_size, "/tmp/audio_spectrum_frames_XXXXXX") >= (int)out_size) {
        return false;
    }
    return mkdtemp(out) != NULL;
#endif
}

static bool probe_audio_duration(const char *input_file, double *duration_out) {
    char *esc_input = shell_escape(input_file);
    char cmd[PATH_MAX * 2];
    FILE *fp;
    char line[256];
    double duration;
    int rc;

    if (esc_input == NULL) {
        return false;
    }

    if (snprintf(
            cmd,
            sizeof(cmd),
            "ffprobe -v error -show_entries format=duration -of default=noprint_wrappers=1:nokey=1 %s",
            esc_input
        ) >= (int)sizeof(cmd)) {
        free(esc_input);
        return false;
    }

    fp = popen(cmd, "r");
    free(esc_input);
    if (fp == NULL) {
        return false;
    }

    if (fgets(line, sizeof(line), fp) == NULL) {
        pclose(fp);
        return false;
    }

    rc = pclose(fp);
    if (rc != 0) {
        return false;
    }

    if (!parse_double(line, &duration)) {
        return false;
    }

    *duration_out = duration;
    return true;
}

static bool extract_audio_data(Visualizer *viz) {
    char pcm_path[PATH_MAX];
    char cmd[PATH_MAX * 3];
    char *esc_input;
    char *esc_pcm;
    FILE *fp;
    long file_size;
    size_t float_count;
    float *tmp_f32;
    size_t i;

    if (snprintf(pcm_path, sizeof(pcm_path), "%s/audio_raw.pcm", viz->temp_dir) >=
        (int)sizeof(pcm_path)) {
        fprintf(stderr, "temporary path too long\n");
        return false;
    }

    esc_input = shell_escape(viz->config.input_file);
    esc_pcm = shell_escape(pcm_path);
    if (esc_input == NULL || esc_pcm == NULL) {
        free(esc_input);
        free(esc_pcm);
        return false;
    }

    if (snprintf(
            cmd,
            sizeof(cmd),
            "ffmpeg -i %s -f f32le -acodec pcm_f32le -ac 1 -ar 22050 -t %.2f -y %s >/dev/null 2>&1",
            esc_input,
            viz->duration_secs,
            esc_pcm
        ) >= (int)sizeof(cmd)) {
        free(esc_input);
        free(esc_pcm);
        fprintf(stderr, "ffmpeg command too long\n");
        return false;
    }

    free(esc_input);
    free(esc_pcm);

    if (!run_command(cmd)) {
        fprintf(stderr, "ffmpeg failed while extracting audio\n");
        return false;
    }

    fp = fopen(pcm_path, "rb");
    if (fp == NULL) {
        fprintf(stderr, "failed to open extracted audio data\n");
        return false;
    }

    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return false;
    }

    file_size = ftell(fp);
    if (file_size < 0) {
        fclose(fp);
        return false;
    }

    if (fseek(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        return false;
    }

    float_count = (size_t)file_size / sizeof(float);
    tmp_f32 = (float *)malloc(float_count * sizeof(float));
    viz->audio_data = (double *)malloc(float_count * sizeof(double));
    if (tmp_f32 == NULL || viz->audio_data == NULL) {
        free(tmp_f32);
        fclose(fp);
        return false;
    }

    if (fread(tmp_f32, sizeof(float), float_count, fp) != float_count) {
        free(tmp_f32);
        fclose(fp);
        return false;
    }
    fclose(fp);

    for (i = 0; i < float_count; i++) {
        viz->audio_data[i] = (double)tmp_f32[i];
    }
    free(tmp_f32);

    viz->audio_len = float_count;
    return true;
}

static void fft_inplace(double *real, double *imag, int n) {
    int i, j, bit;

    j = 0;
    for (i = 1; i < n; i++) {
        bit = n >> 1;
        while (j & bit) {
            j ^= bit;
            bit >>= 1;
        }
        j ^= bit;

        if (i < j) {
            double tr = real[i];
            double ti = imag[i];
            real[i] = real[j];
            imag[i] = imag[j];
            real[j] = tr;
            imag[j] = ti;
        }
    }

    for (int len = 2; len <= n; len <<= 1) {
        double ang = -2.0 * PI / (double)len;
        double wlen_r = cos(ang);
        double wlen_i = sin(ang);

        for (i = 0; i < n; i += len) {
            double w_r = 1.0;
            double w_i = 0.0;

            for (j = 0; j < len / 2; j++) {
                int u = i + j;
                int v = i + j + len / 2;
                double vr = real[v] * w_r - imag[v] * w_i;
                double vi = real[v] * w_i + imag[v] * w_r;

                real[v] = real[u] - vr;
                imag[v] = imag[u] - vi;
                real[u] += vr;
                imag[u] += vi;

                {
                    double nw_r = w_r * wlen_r - w_i * wlen_i;
                    double nw_i = w_r * wlen_i + w_i * wlen_r;
                    w_r = nw_r;
                    w_i = nw_i;
                }
            }
        }
    }
}

static bool precompute_bin_ranges(Visualizer *viz) {
    int bars = viz->config.bar_count;
    double min_freq = 80.0;
    double max_freq = 8000.0;
    double fft_bin_width = (double)SAMPLE_RATE / (double)WINDOW_SIZE;

    viz->freq_start_bins = (int *)malloc((size_t)bars * sizeof(int));
    viz->freq_end_bins = (int *)malloc((size_t)bars * sizeof(int));
    if (viz->freq_start_bins == NULL || viz->freq_end_bins == NULL) {
        return false;
    }

    for (int i = 0; i < bars; i++) {
        double f0 = min_freq * pow(max_freq / min_freq, (double)i / (double)bars);
        double f1 = min_freq * pow(max_freq / min_freq, (double)(i + 1) / (double)bars);
        int start = (int)(f0 / fft_bin_width);
        int end = (int)(f1 / fft_bin_width);

        if (start < 0) {
            start = 0;
        }
        if (end < 0) {
            end = 0;
        }
        if (start >= WINDOW_SIZE / 2) {
            start = WINDOW_SIZE / 2 - 1;
        }
        if (end >= WINDOW_SIZE / 2) {
            end = WINDOW_SIZE / 2 - 1;
        }
        if (end < start) {
            end = start;
        }

        viz->freq_start_bins[i] = start;
        viz->freq_end_bins[i] = end;
    }

    return true;
}

static bool precompute_spectrum(Visualizer *viz, double progress_start, double progress_end) {
    int hop_length;
    double hamming[WINDOW_SIZE];
    double real[WINDOW_SIZE];
    double imag[WINDOW_SIZE];
    double magnitudes[WINDOW_SIZE / 2];
    size_t frame;
    size_t report_step;
    int last_percent_tenths = -1;

    hop_length = SAMPLE_RATE / viz->config.fps;
    viz->spectrum_data =
        (double *)calloc(viz->total_frames * (size_t)viz->config.bar_count, sizeof(double));
    if (viz->spectrum_data == NULL) {
        return false;
    }

    if (!precompute_bin_ranges(viz)) {
        return false;
    }

    for (int i = 0; i < WINDOW_SIZE; i++) {
        hamming[i] = 0.54 - 0.46 * cos(2.0 * PI * (double)i / (double)(WINDOW_SIZE - 1));
    }

    report_step = progress_report_step(viz->total_frames, 120);
    emit_progress_line("Queued", viz->total_frames, progress_start, &last_percent_tenths, true);

    for (frame = 0; frame < viz->total_frames; frame++) {
        size_t start_idx = frame * (size_t)hop_length;
        size_t end_idx = start_idx + WINDOW_SIZE;

        if (end_idx > viz->audio_len) {
            end_idx = viz->audio_len;
        }

        for (int i = 0; i < WINDOW_SIZE; i++) {
            real[i] = 0.0;
            imag[i] = 0.0;
        }

        if (start_idx < viz->audio_len) {
            size_t copy_len = end_idx - start_idx;
            for (size_t i = 0; i < copy_len; i++) {
                real[i] = viz->audio_data[start_idx + i];
            }
        }

        for (int i = 0; i < WINDOW_SIZE; i++) {
            real[i] *= hamming[i];
        }

        fft_inplace(real, imag, WINDOW_SIZE);

        for (int i = 0; i < WINDOW_SIZE / 2; i++) {
            magnitudes[i] = sqrt(real[i] * real[i] + imag[i] * imag[i]);
        }

        for (int b = 0; b < viz->config.bar_count; b++) {
            int start_bin = viz->freq_start_bins[b];
            int end_bin = viz->freq_end_bins[b];
            double sum = 0.0;
            int count = 0;
            double val;
            double prev;

            for (int i = start_bin; i <= end_bin; i++) {
                sum += magnitudes[i];
                count++;
            }

            val = count > 0 ? sum / (double)count : 0.0;
            val /= (double)WINDOW_SIZE;
            if (val > 0.0) {
                val = log10(val * 1000.0 + 1.0) / 3.0;
                val = clamp01(val);
            }

            if (frame > 0) {
                prev = viz->spectrum_data[(frame - 1) * (size_t)viz->config.bar_count + (size_t)b];
                val = val * 0.85 + prev * 0.15;
            }

            viz->spectrum_data[frame * (size_t)viz->config.bar_count + (size_t)b] = val;
        }

        if ((frame + 1) % report_step == 0 || frame + 1 == viz->total_frames) {
            double stage_fraction = (double)(frame + 1) / (double)viz->total_frames;
            double overall_percent =
                map_stage_progress(stage_fraction, progress_start, progress_end);
            emit_progress_line(
                "Queued",
                viz->total_frames,
                overall_percent,
                &last_percent_tenths,
                false
            );
        }
    }

    emit_progress_line("Queued", viz->total_frames, progress_end, &last_percent_tenths, true);
    return true;
}

static void draw_bars(Image *img, const Visualizer *viz, const double *magnitudes) {
    double h = (double)viz->config.height;

    for (int i = 0; i < viz->config.bar_count; i++) {
        double m = magnitudes[i];
        double base_height = 5.0;
        double bar_height;
        double display_mag;
        double x;
        double bar_width;
        double y;
        Color color;

        if (m < 0.05) {
            bar_height = base_height + m * h * 0.2;
            display_mag = m * 2.0;
        } else {
            bar_height = base_height + m * h * 0.7;
            display_mag = m;
        }

        color = get_color(viz->config.color_scheme, display_mag);
        x = (double)viz->bar_positions[i];
        bar_width = (double)viz->bar_width * 0.8;
        y = h - bar_height;

        draw_rect(img, x, y, bar_width, bar_height, color);

        if (m > 0.5) {
            draw_rect(img, x - 2.0, y - 2.0, bar_width + 4.0, bar_height + 4.0, rgb(255, 255, 255));
        }
    }
}

static void draw_circular(Image *img, const Visualizer *viz, const double *magnitudes) {
    double angle_step = 2.0 * PI / (double)viz->config.bar_count;
    double min_radius = 80.0;
    double max_radius = ((double)(viz->config.width < viz->config.height ? viz->config.width
                                                                         : viz->config.height) /
                         2.0) -
                        50.0;
    double cx = (double)viz->config.width / 2.0;
    double cy = (double)viz->config.height / 2.0;

    for (int i = 0; i < viz->config.bar_count; i++) {
        double m = magnitudes[i];
        double angle = (double)i * angle_step;
        double radius;
        double display_mag;
        double x1, y1, x2, y2;
        Color color;

        if (m < 0.01) {
            radius = min_radius + 5.0;
            display_mag = 0.1;
        } else {
            radius = min_radius + m * (max_radius - min_radius);
            display_mag = m;
        }

        color = get_color(viz->config.color_scheme, display_mag);
        x1 = cx + min_radius * cos(angle);
        y1 = cy + min_radius * sin(angle);
        x2 = cx + radius * cos(angle);
        y2 = cy + radius * sin(angle);

        draw_thick_line(img, x1, y1, x2, y2, 8.0, color);
        if (m > 0.5) {
            draw_thick_line(img, x1, y1, x2, y2, 12.0, rgb(255, 255, 255));
        }
    }
}

static void draw_wave(Image *img, const Visualizer *viz, const double *magnitudes) {
    double y_center = (double)viz->config.height / 2.0;
    double x_step = (double)viz->config.width / (double)viz->config.bar_count;

    for (int i = 0; i < viz->config.bar_count; i++) {
        double x = (double)i * x_step;
        double wave_height = 20.0 + magnitudes[i] * 150.0;
        Color color = get_color(viz->config.color_scheme, magnitudes[i]);

        draw_thick_line(img, x, y_center - wave_height, x, y_center + wave_height, 3.0, color);
    }
}

static void draw_radial(Image *img, const Visualizer *viz, const double *magnitudes) {
    double angle_step = 2.0 * PI / (double)viz->config.bar_count;
    double base_radius = 50.0;
    double cx = (double)viz->config.width / 2.0;
    double cy = (double)viz->config.height / 2.0;

    for (int i = 0; i < viz->config.bar_count; i++) {
        double m = magnitudes[i];
        double angle = (double)i * angle_step;
        double length;
        double display_mag;
        double x1, y1, x2, y2;
        Color color;

        if (m < 0.01) {
            length = 10.0;
            display_mag = 0.1;
        } else {
            length = 10.0 + m * 300.0;
            display_mag = m;
        }

        x1 = cx + base_radius * cos(angle);
        y1 = cy + base_radius * sin(angle);
        x2 = cx + (base_radius + length) * cos(angle);
        y2 = cy + (base_radius + length) * sin(angle);
        color = get_color(viz->config.color_scheme, display_mag);

        draw_thick_line(img, x1, y1, x2, y2, 10.0, color);
        if (m > 0.5) {
            draw_thick_line(img, x1, y1, x2, y2, 14.0, rgb(255, 255, 255));
        }
    }
}

static void draw_line_viz(Image *img, const Visualizer *viz, const double *magnitudes) {
    double x_step;
    double prev_x;
    double prev_y;

    if (viz->config.bar_count < 2) {
        return;
    }

    x_step = (double)viz->config.width / (double)(viz->config.bar_count - 1);
    prev_x = 0.0;
    prev_y =
        (double)viz->config.height - 50.0 - magnitudes[0] * ((double)viz->config.height - 100.0);

    for (int i = 1; i < viz->config.bar_count; i++) {
        double m = magnitudes[i];
        double x = (double)i * x_step;
        double y = (double)viz->config.height - 50.0 - m * ((double)viz->config.height - 100.0);
        Color color = get_color(viz->config.color_scheme, m);

        draw_thick_line(img, prev_x, prev_y, x, y, 5.0, color);
        if (m > 0.5) {
            draw_thick_line(img, prev_x, prev_y, x, y, 8.0, rgb(255, 255, 255));
        }

        prev_x = x;
        prev_y = y;
    }
}

static void draw_dots(Image *img, const Visualizer *viz, const double *magnitudes) {
    double x_step = (double)viz->config.width / (double)viz->config.bar_count;

    for (int i = 0; i < viz->config.bar_count; i++) {
        double m = magnitudes[i];
        double x = (double)i * x_step + x_step / 2.0;
        int num_dots = (int)(1.0 + m * 10.0);

        for (int j = 0; j < num_dots; j++) {
            double y = (double)viz->config.height - 20.0 - ((double)j * 30.0) - m * 300.0;
            double atten = m * fmax(0.0, 1.0 - (double)j / 10.0);
            Color color;
            int radius;

            if (y < 20.0) {
                break;
            }

            color = get_color(viz->config.color_scheme, atten);
            radius = (int)(3.0 + m * 5.0);
            draw_filled_circle(img, (int)x, (int)y, radius, color);

            if (m > 0.5) {
                draw_filled_circle(img, (int)x, (int)y, radius + 3, rgb(255, 255, 255));
            }
        }
    }
}

static void draw_mirror(Image *img, const Visualizer *viz, const double *magnitudes) {
    double y_center = (double)viz->config.height / 2.0;

    for (int i = 0; i < viz->config.bar_count; i++) {
        double m = magnitudes[i];
        double bar_height;
        double display_mag;
        Color color;
        double x = (double)viz->bar_positions[i];
        double bar_width = (double)viz->bar_width * 0.8;

        if (m < 0.01) {
            bar_height = 5.0;
            display_mag = 0.1;
        } else {
            bar_height = 5.0 + m * (double)viz->config.height * 0.35;
            display_mag = m;
        }

        color = get_color(viz->config.color_scheme, display_mag);
        draw_rect(img, x, y_center - bar_height, bar_width, bar_height, color);
        draw_rect(img, x, y_center, bar_width, bar_height, color);

        if (m > 0.5) {
            draw_rect(
                img,
                x - 2.0,
                y_center - bar_height - 2.0,
                bar_width + 4.0,
                bar_height * 2.0 + 4.0,
                rgb(255, 255, 255)
            );
        }
    }
}

static void draw_spiral(Image *img, const Visualizer *viz, const double *magnitudes) {
    double turns = 2.0;
    double max_radius = ((double)(viz->config.width < viz->config.height ? viz->config.width
                                                                         : viz->config.height) /
                         2.0) -
                        50.0;
    double cx = (double)viz->config.width / 2.0;
    double cy = (double)viz->config.height / 2.0;

    for (int i = 0; i < viz->config.bar_count; i++) {
        double m = magnitudes[i];
        double angle_start = ((double)i / (double)viz->config.bar_count) * 2.0 * PI * turns;
        double angle_end = ((double)(i + 1) / (double)viz->config.bar_count) * 2.0 * PI * turns;
        Color color = get_color(viz->config.color_scheme, m);
        double prev_x = 0.0;
        double prev_y = 0.0;

        for (int j = 0; j < 10; j++) {
            double t = (double)j / 9.0;
            double angle = angle_start + t * (angle_end - angle_start);
            double radius = 50.0 + (angle / (2.0 * PI * turns)) * max_radius + m * 50.0;
            double x = cx + radius * cos(angle);
            double y = cy + radius * sin(angle);

            if (j > 0) {
                double thickness = 2.0 + m * 8.0;
                draw_thick_line(img, prev_x, prev_y, x, y, thickness, color);
            }

            prev_x = x;
            prev_y = y;
        }
    }
}

static void generate_frame(const Visualizer *viz, size_t frame_idx, Image *img) {
    const double *magnitudes =
        viz->spectrum_data + frame_idx * (size_t)viz->config.bar_count;

    switch (viz->config.vis_type) {
        case VIS_BARS:
            draw_bars(img, viz, magnitudes);
            break;
        case VIS_CIRCULAR:
            draw_circular(img, viz, magnitudes);
            break;
        case VIS_WAVE:
            draw_wave(img, viz, magnitudes);
            break;
        case VIS_RADIAL:
            draw_radial(img, viz, magnitudes);
            break;
        case VIS_LINE:
            draw_line_viz(img, viz, magnitudes);
            break;
        case VIS_DOTS:
            draw_dots(img, viz, magnitudes);
            break;
        case VIS_MIRROR:
            draw_mirror(img, viz, magnitudes);
            break;
        case VIS_SPIRAL:
            draw_spiral(img, viz, magnitudes);
            break;
    }
}

static bool render_single_frame(const Visualizer *viz, const char *frame_dir, size_t i) {
    char filename[PATH_MAX];
    Image img;

    if (snprintf(filename, sizeof(filename), "%s/frame_%06zu.ppm", frame_dir, i) >=
        (int)sizeof(filename)) {
        return false;
    }

    if (!image_create(&img, viz->config.width, viz->config.height, bg_to_color(viz->config.bg_color))) {
        return false;
    }

    generate_frame(viz, i, &img);

    if (!write_ppm(filename, &img)) {
        image_destroy(&img);
        return false;
    }

    image_destroy(&img);
    return true;
}

static bool generate_frames_sequential(
    const Visualizer *viz,
    const char *frame_dir,
    double progress_start,
    double progress_end
) {
    size_t report_step = progress_report_step(viz->total_frames, 120);
    int last_percent_tenths = -1;

    emit_progress_line("Processed", viz->total_frames, progress_start, &last_percent_tenths, true);

    for (size_t i = 0; i < viz->total_frames; i++) {
        if (!render_single_frame(viz, frame_dir, i)) {
            fprintf(stderr, "failed to render frame %zu\n", i);
            return false;
        }

        if ((i + 1) % report_step == 0 || i + 1 == viz->total_frames) {
            double stage_fraction = (double)(i + 1) / (double)viz->total_frames;
            double overall_percent =
                map_stage_progress(stage_fraction, progress_start, progress_end);
            emit_progress_line(
                "Processed",
                viz->total_frames,
                overall_percent,
                &last_percent_tenths,
                false
            );
        }
    }

    emit_progress_line("Processed", viz->total_frames, progress_end, &last_percent_tenths, true);
    return true;
}

static void *frame_worker(void *arg) {
    WorkerCtx *ctx = (WorkerCtx *)arg;

    while (1) {
        size_t i;
        size_t done;

        if (atomic_load(ctx->error_flag) != 0) {
            return NULL;
        }

        i = atomic_fetch_add(ctx->next_frame, 1);
        if (i >= ctx->viz->total_frames) {
            break;
        }

        if (!render_single_frame(ctx->viz, ctx->frame_dir, i)) {
            atomic_store(ctx->error_flag, 1);
            return NULL;
        }

        done = atomic_fetch_add(ctx->completed, 1) + 1;
        if (done % ctx->report_step == 0 || done == ctx->viz->total_frames) {
            double stage_fraction = (double)done / (double)ctx->viz->total_frames;
            double overall_percent =
                map_stage_progress(stage_fraction, ctx->progress_start, ctx->progress_end);

            emit_progress_line("Processed", ctx->viz->total_frames, overall_percent, NULL, false);
        }
    }

    return NULL;
}

static bool generate_frames_parallel(
    const Visualizer *viz,
    const char *frame_dir,
    double progress_start,
    double progress_end
) {
    int cpu = get_cpu_count();
    int thread_count;
    pthread_t *threads;
    WorkerCtx ctx;
    atomic_size_t next_frame;
    atomic_size_t completed;
    atomic_int error_flag;

    thread_count = cpu;
    if (thread_count > 16) {
        thread_count = 16;
    }
    if (thread_count < 1) {
        thread_count = 1;
    }

    threads = (pthread_t *)malloc((size_t)thread_count * sizeof(pthread_t));
    if (threads == NULL) {
        return false;
    }

    atomic_init(&next_frame, 0);
    atomic_init(&completed, 0);
    atomic_init(&error_flag, 0);

    ctx.viz = (Visualizer *)viz;
    ctx.next_frame = &next_frame;
    ctx.completed = &completed;
    ctx.error_flag = &error_flag;
    ctx.frame_dir = frame_dir;
    ctx.report_step = progress_report_step(viz->total_frames, 120);
    ctx.progress_start = progress_start;
    ctx.progress_end = progress_end;

    emit_progress_line("Processed", viz->total_frames, progress_start, NULL, true);

    for (int i = 0; i < thread_count; i++) {
        if (pthread_create(&threads[i], NULL, frame_worker, &ctx) != 0) {
            atomic_store(&error_flag, 1);
            for (int j = 0; j < i; j++) {
                pthread_join(threads[j], NULL);
            }
            free(threads);
            return false;
        }
    }

    for (int i = 0; i < thread_count; i++) {
        pthread_join(threads[i], NULL);
    }

    free(threads);
    emit_progress_line("Processed", viz->total_frames, progress_end, NULL, true);
    return atomic_load(&error_flag) == 0;
}

static bool parse_ffmpeg_timestamp_seconds(const char *timestamp, double *seconds_out) {
    int hours;
    int minutes;
    double seconds;

    if (timestamp == NULL || seconds_out == NULL) {
        return false;
    }

    if (sscanf(timestamp, "%d:%d:%lf", &hours, &minutes, &seconds) != 3) {
        return false;
    }

    if (hours < 0 || minutes < 0 || seconds < 0.0) {
        return false;
    }

    *seconds_out = (double)hours * 3600.0 + (double)minutes * 60.0 + seconds;
    return true;
}

static bool assemble_video(
    const Visualizer *viz,
    const char *frame_dir,
    double progress_start,
    double progress_end
) {
    char *esc_input = shell_escape(viz->config.input_file);
    char *esc_output = shell_escape(viz->config.output_file);
    char frame_pattern[PATH_MAX];
    char *esc_frame_pattern;
    char cmd[PATH_MAX * 6];
    FILE *ffmpeg_output;
    char line[1024];
    int last_percent_tenths = -1;
    bool ok;

    if (esc_input == NULL || esc_output == NULL) {
        free(esc_input);
        free(esc_output);
        return false;
    }

    if (snprintf(frame_pattern, sizeof(frame_pattern), "%s/frame_%%06d.ppm", frame_dir) >=
        (int)sizeof(frame_pattern)) {
        free(esc_input);
        free(esc_output);
        return false;
    }

    esc_frame_pattern = shell_escape(frame_pattern);
    if (esc_frame_pattern == NULL) {
        free(esc_input);
        free(esc_output);
        return false;
    }

    if (snprintf(
            cmd,
            sizeof(cmd),
            "ffmpeg -v error -nostats -progress pipe:1 -framerate %d -i %s -i %s -c:v libx264 "
            "-preset ultrafast -pix_fmt yuv420p -c:a aac -b:a 192k -shortest -y %s 2>&1",
            viz->config.fps,
            esc_frame_pattern,
            esc_input,
            esc_output
        ) >= (int)sizeof(cmd)) {
        free(esc_input);
        free(esc_output);
        free(esc_frame_pattern);
        return false;
    }

    printf("Assembling video with audio...\n");
    fflush(stdout);
    emit_progress_line("Processed", viz->total_frames, progress_start, &last_percent_tenths, true);

    ffmpeg_output = popen(cmd, "r");
    if (ffmpeg_output == NULL) {
        free(esc_input);
        free(esc_output);
        free(esc_frame_pattern);
        return false;
    }

    while (fgets(line, sizeof(line), ffmpeg_output) != NULL) {
        size_t line_len = strlen(line);

        while (line_len > 0 && (line[line_len - 1] == '\n' || line[line_len - 1] == '\r')) {
            line[--line_len] = '\0';
        }

        if (strncmp(line, "out_time_us=", 12) == 0 || strncmp(line, "out_time_ms=", 12) == 0) {
            const char *value = line + 12;
            char *end = NULL;
            long long raw_value = strtoll(value, &end, 10);
            double seconds;
            double stage_fraction;
            double overall_percent;

            if (end == value || *end != '\0' || raw_value < 0) {
                continue;
            }

            seconds = (double)raw_value / 1000000.0;
            stage_fraction = viz->duration_secs > 0.0 ? seconds / viz->duration_secs : 0.0;
            overall_percent = map_stage_progress(stage_fraction, progress_start, progress_end);
            emit_progress_line(
                "Processed",
                viz->total_frames,
                overall_percent,
                &last_percent_tenths,
                false
            );
            continue;
        }

        if (strncmp(line, "out_time=", 9) == 0) {
            double seconds;
            double stage_fraction;
            double overall_percent;

            if (!parse_ffmpeg_timestamp_seconds(line + 9, &seconds)) {
                continue;
            }

            stage_fraction = viz->duration_secs > 0.0 ? seconds / viz->duration_secs : 0.0;
            overall_percent = map_stage_progress(stage_fraction, progress_start, progress_end);
            emit_progress_line(
                "Processed",
                viz->total_frames,
                overall_percent,
                &last_percent_tenths,
                false
            );
            continue;
        }

        if (strcmp(line, "progress=end") == 0) {
            emit_progress_line(
                "Processed",
                viz->total_frames,
                progress_end,
                &last_percent_tenths,
                true
            );
            continue;
        }

        if (line[0] != '\0' && strchr(line, '=') == NULL) {
            fprintf(stderr, "%s\n", line);
        }
    }

    ok = pclose(ffmpeg_output) == 0;
    if (ok) {
        emit_progress_line(
            "Processed",
            viz->total_frames,
            progress_end,
            &last_percent_tenths,
            true
        );
    }

    free(esc_input);
    free(esc_output);
    free(esc_frame_pattern);

    return ok;
}

static bool init_visualizer(Visualizer *viz, const Config *config) {
    memset(viz, 0, sizeof(*viz));
    viz->config = *config;

    viz->bar_width = viz->config.width / viz->config.bar_count;
    if (viz->bar_width < 1) {
        viz->bar_width = 1;
    }

    viz->bar_positions = (int *)malloc((size_t)viz->config.bar_count * sizeof(int));
    if (viz->bar_positions == NULL) {
        return false;
    }

    for (int i = 0; i < viz->config.bar_count; i++) {
        viz->bar_positions[i] = i * viz->bar_width;
    }

    if (!create_temp_dir(viz->temp_dir, sizeof(viz->temp_dir))) {
        fprintf(stderr, "failed to create temporary directory\n");
        return false;
    }

    return true;
}

static bool load_audio(Visualizer *viz) {
    double file_duration;

    if (!probe_audio_duration(viz->config.input_file, &file_duration)) {
        fprintf(stderr, "ffprobe failed to read duration\n");
        return false;
    }

    if (viz->config.duration > 0.0 && viz->config.duration < file_duration) {
        viz->duration_secs = viz->config.duration;
    } else {
        viz->duration_secs = file_duration;
    }

    viz->total_frames = (size_t)(viz->duration_secs * (double)viz->config.fps);
    if (viz->total_frames == 0) {
        fprintf(stderr, "computed frame count is zero\n");
        return false;
    }

    printf("Audio duration: %.1f seconds, %zu frames\n", viz->duration_secs, viz->total_frames);

    return extract_audio_data(viz);
}

static bool create_video(Visualizer *viz) {
    const double precompute_start = 2.0;
    const double precompute_end = 35.0;
    const double render_start = 35.0;
    const double render_end = 90.0;
    const double assemble_start = 90.0;
    const double assemble_end = 99.0;
    bool ok;

    if (!load_audio(viz)) {
        return false;
    }

    emit_progress_line("Queued", viz->total_frames, 1.0, NULL, true);

    printf("Pre-computing spectrum data...\n");
    if (!precompute_spectrum(viz, precompute_start, precompute_end)) {
        return false;
    }

    printf("Generating %zu frames...\n", viz->total_frames);
    if (viz->config.process_type == PROCESS_FAST) {
        ok = generate_frames_sequential(viz, viz->temp_dir, render_start, render_end);
    } else {
        ok = generate_frames_parallel(viz, viz->temp_dir, render_start, render_end);
    }
    if (!ok) {
        return false;
    }

    return assemble_video(viz, viz->temp_dir, assemble_start, assemble_end);
}

int main(int argc, char **argv) {
    Config cfg;
    Visualizer viz;
    struct timespec t0;
    struct timespec t1;
    double elapsed;
    struct stat out_stat;

    if (!check_tool_exists("ffmpeg") || !check_tool_exists("ffprobe")) {
        fprintf(stderr, "ffmpeg and ffprobe must be available in PATH\n");
        return 1;
    }

    if (!parse_args(argc, argv, &cfg)) {
        free_config(&cfg);
        return 1;
    }

    printf("Processing audio file: %s\n", cfg.input_file);
    clock_gettime(CLOCK_MONOTONIC, &t0);

    if (!init_visualizer(&viz, &cfg)) {
        free_config(&cfg);
        free_visualizer(&viz);
        return 1;
    }

    if (!create_video(&viz)) {
        remove_temp_dir(viz.temp_dir);
        free_visualizer(&viz);
        free_config(&cfg);
        return 1;
    }

    clock_gettime(CLOCK_MONOTONIC, &t1);
    elapsed = (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9;

    if (stat(cfg.output_file, &out_stat) != 0) {
        fprintf(stderr, "failed to stat output file: %s\n", cfg.output_file);
        remove_temp_dir(viz.temp_dir);
        free_visualizer(&viz);
        free_config(&cfg);
        return 1;
    }

    printf("\nVideo created successfully: %s\n", cfg.output_file);
    printf("Total processing time: %.1f seconds\n", elapsed);
    printf("Output file size: %.1f MB\n", (double)out_stat.st_size / (1024.0 * 1024.0));

    remove_temp_dir(viz.temp_dir);
    free_visualizer(&viz);
    free_config(&cfg);
    return 0;
}
