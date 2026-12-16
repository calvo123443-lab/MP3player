/*
 * MP3 Player para PSP / PPSSPP
 *
 * Controles:
 *   Cima/Baixo ou Analogico : navegar na lista
 *   X                       : tocar / pausar / confirmar
 *   L / R                   : musica anterior / proxima
 *   SELECT                  : abre/fecha o navegador de pastas
 *   O (Circulo)             : (no navegador) subir uma pasta
 */

#include <pspkernel.h>
#include <pspdebug.h>
#include <pspdisplay.h>
#include <pspctrl.h>
#include <pspaudio.h>
#include <pspmp3.h>
#include <psputility.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

PSP_MODULE_INFO("MP3Player", 0, 1, 0);
PSP_MAIN_THREAD_ATTR(PSP_THREAD_ATTR_USER);

#define CFG_PATH     "ms0:/PSP/MP3Player.cfg"
#define DEFAULT_DIR  "ms0:/MUSIC"
#define MAX_ENTRIES  1024
#define VISIBLE      26
#define LIST_ROW     4

/* ------------------------------------------------------------------ */
/* Callback de saida (botao HOME)                                      */
/* ------------------------------------------------------------------ */
static int exit_cb(int a1, int a2, void *c) { sceKernelExitGame(); return 0; }
static int cb_thread(SceSize args, void *argp) {
    int id = sceKernelCreateCallback("exit_cb", exit_cb, NULL);
    sceKernelRegisterExitCallback(id);
    sceKernelSleepThreadCB();
    return 0;
}
static void setup_callbacks(void) {
    int t = sceKernelCreateThread("cb_thread", cb_thread, 0x11, 0xFA0, 0, NULL);
    if (t >= 0) sceKernelStartThread(t, 0, NULL);
}

/* ------------------------------------------------------------------ */
/* Listas de arquivos                                                  */
/* ------------------------------------------------------------------ */
typedef struct {
    char name[256];
    int kind;            /* 0 = usar pasta, 1 = subir, 2 = pasta, 3 = arquivo mp3 */
} Entry;

typedef struct {
    Entry e[MAX_ENTRIES];
    int n;
} List;

static List tracks;      /* musicas da pasta atual de musicas */
static List browse;      /* navegador de pastas */

static int cmp_entries(const void *a, const void *b) {
    const char *x = ((const Entry *)a)->name;
    const char *y = ((const Entry *)b)->name;
    while (*x && *y) {
        int cx = tolower((unsigned char)*x), cy = tolower((unsigned char)*y);
        if (cx != cy) return cx - cy;
        x++; y++;
    }
    return tolower((unsigned char)*x) - tolower((unsigned char)*y);
}

static int has_mp3_ext(const char *n) {
    int l = strlen(n);
    if (l < 4) return 0;
    return n[l-4] == '.' && tolower((unsigned char)n[l-3]) == 'm' &&
           tolower((unsigned char)n[l-2]) == 'p' && n[l-1] == '3';
}

static void join_path(char *out, int size, const char *base, const char *name) {
    int l = strlen(base);
    snprintf(out, size, "%s%s%s", base, (l > 0 && base[l-1] == '/') ? "" : "/", name);
}

static void go_up(char *p) {
    int l = strlen(p);
    if (l > 5 && p[l-1] == '/') { p[l-1] = 0; }
    char *s = strrchr(p, '/');
    if (!s) return;
    if (s - p <= 4) p[5] = 0;   /* "ms0:/" */
    else *s = 0;
}

/* modo 0: lista mp3 ; modo 1: lista pastas */
static void scan_dir(const char *path, List *l, int mode) {
    int first = l->n;
    SceUID d = sceIoDopen(path);
    if (d < 0) return;
    SceIoDirent de;
    memset(&de, 0, sizeof(de));
    while (sceIoDread(d, &de) > 0 && l->n < MAX_ENTRIES) {
        int isdir = FIO_S_ISDIR(de.d_stat.st_mode);
        if (de.d_name[0] != '.') {
            if (mode == 0 && !isdir && has_mp3_ext(de.d_name)) {
                strncpy(l->e[l->n].name, de.d_name, 255);
                l->e[l->n].name[255] = 0;
                l->e[l->n].kind = 3;
                l->n++;
            } else if (mode == 1 && isdir) {
                strncpy(l->e[l->n].name, de.d_name, 255);
                l->e[l->n].name[255] = 0;
                l->e[l->n].kind = 2;
                l->n++;
            }
        }
        memset(&de, 0, sizeof(de));
    }
    sceIoDclose(d);
    qsort(&l->e[first], l->n - first, sizeof(Entry), cmp_entries);
}

/* ------------------------------------------------------------------ */
/* Player (thread de audio usando sceMp3)                              */
/* ------------------------------------------------------------------ */
static volatile int g_req = 0;        /* pedido de nova musica   */
static volatile int g_quit = 0;
static volatile int g_paused = 0;
static volatile int g_playing = 0;    /* thread esta tocando algo */
static volatile int g_ended = 0;      /* musica terminou sozinha  */
static char g_req_path[300];

static unsigned char mp3_buf[16 * 1024] __attribute__((aligned(64)));
static short pcm_buf[16 * (1152 / 2)] __attribute__((aligned(64)));

static int fill_stream(int fd, int handle) {
    SceUChar8 *dest;
    SceInt32 want, pos;
    if (sceMp3GetInfoToAddStreamData(handle, &dest, &want, &pos) < 0) return -1;
    sceIoLseek32(fd, pos, PSP_SEEK_SET);
    int rd = sceIoRead(fd, dest, want);
    if (rd < 0) return -1;
    if (rd == 0) return 0;
    if (sceMp3NotifyAddStreamData(handle, rd) < 0) return -1;
    return rd;
}

/* retorna 1 se terminou naturalmente (ou erro), 0 se foi interrompida */
static int play_file(const char *path) {
    int fd = sceIoOpen(path, PSP_O_RDONLY, 0777);
    if (fd < 0) { sceKernelDelayThread(300000); return 1; }

    int size = sceIoLseek32(fd, 0, PSP_SEEK_END);
    sceIoLseek32(fd, 0, PSP_SEEK_SET);

    /* pula tag ID3v2 se existir */
    int start = 0;
    unsigned char hdr[10];
    if (sceIoRead(fd, hdr, 10) == 10 && hdr[0] == 'I' && hdr[1] == 'D' && hdr[2] == '3') {
        start = 10 + (((hdr[6] & 0x7f) << 21) | ((hdr[7] & 0x7f) << 14) |
                      ((hdr[8] & 0x7f) << 7)  |  (hdr[9] & 0x7f));
    }
    sceIoLseek32(fd, 0, PSP_SEEK_SET);

    SceMp3InitArg arg;
    memset(&arg, 0, sizeof(arg));
    arg.mp3StreamStart = start;
    arg.mp3StreamEnd = size;
    arg.mp3Buf = (unsigned char *)mp3_buf;
    arg.mp3BufSize = sizeof(mp3_buf);
    arg.pcmBuf = (unsigned char *)pcm_buf;
    arg.pcmBufSize = sizeof(pcm_buf);

    int h = sceMp3ReserveMp3Handle(&arg);
    if (h < 0) { sceIoClose(fd); sceKernelDelayThread(300000); return 1; }

    fill_stream(fd, h);
    if (sceMp3Init(h) < 0) {
        sceMp3ReleaseMp3Handle(h);
        sceIoClose(fd);
        sceKernelDelayThread(300000);
        return 1;
    }
    sceMp3SetLoopNum(h, 0);

    int rate = sceMp3GetSamplingRate(h);
    int chn  = sceMp3GetMp3ChannelNum(h);
    int maxs = sceMp3GetMaxOutputSample(h);
    int ach  = sceAudioSRCChReserve(maxs, rate, chn);

    int natural = 0;
    while (!g_req && !g_quit) {
        if (g_paused) { sceKernelDelayThread(30000); continue; }
        if (sceMp3CheckStreamDataNeeded(h) > 0) fill_stream(fd, h);
        short *out;
        int n = sceMp3Decode(h, &out);
        if (n <= 0) { natural = 1; break; }
        if (ach >= 0) sceAudioSRCOutputBlocking(PSP_AUDIO_VOLUME_MAX, out);
    }

    if (ach >= 0) sceAudioSRCChRelease();
    sceMp3ReleaseMp3Handle(h);
    sceIoClose(fd);
    return natural;
}

static int player_thread(SceSize a, void *p) {
    while (!g_quit) {
        if (!g_req) { sceKernelDelayThread(20000); continue; }
        char path[300];
        strncpy(path, g_req_path, 299);
        path[299] = 0;
        g_req = 0;
        g_ended = 0;
        g_playing = 1;
        int natural = play_file(path);
        if (!g_req) g_playing = 0;
        if (natural) g_ended = 1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Config                                                              */
/* ------------------------------------------------------------------ */
static char music_dir[256] = DEFAULT_DIR;

static void load_cfg(void) {
    FILE *f = fopen(CFG_PATH, "r");
    if (!f) return;
    char buf[256];
    if (fgets(buf, sizeof(buf), f)) {
        int l = strlen(buf);
        while (l > 0 && (buf[l-1] == '\n' || buf[l-1] == '\r')) buf[--l] = 0;
        if (l > 0) strcpy(music_dir, buf);
    }
    fclose(f);
}

static void save_cfg(void) {
    FILE *f = fopen(CFG_PATH, "w");
    if (!f) return;
    fprintf(f, "%s\n", music_dir);
    fclose(f);
}

/* ------------------------------------------------------------------ */
/* Interface                                                           */
/* ------------------------------------------------------------------ */
static void row(int y, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
#include <stdarg.h>
static void row(int y, const char *fmt, ...) {
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    pspDebugScreenSetXY(0, y);
    pspDebugScreenPrintf("%-68.68s", buf);
}

static int mode = 0;                 /* 0 = player, 1 = navegador */
static int sel = 0, scroll = 0;      /* player */
static int bsel = 0, bscroll = 0;    /* navegador */
static int playing_idx = -1;
static char browse_dir[256];

static void rescan_tracks(void) {
    tracks.n = 0;
    scan_dir(music_dir, &tracks, 0);
    sel = 0; scroll = 0; playing_idx = -1;
}

static void rescan_browse(void) {
    browse.n = 0;
    strcpy(browse.e[browse.n].name, "[ USAR ESTA PASTA ]");
    browse.e[browse.n++].kind = 0;
    if (strlen(browse_dir) > 5) {
        strcpy(browse.e[browse.n].name, ".. (voltar)");
        browse.e[browse.n++].kind = 1;
    }
    scan_dir(browse_dir, &browse, 1);
    bsel = 0; bscroll = 0;
}

static void play_track(int i) {
    if (i < 0 || i >= tracks.n) return;
    join_path(g_req_path, sizeof(g_req_path), music_dir, tracks.e[i].name);
    playing_idx = i;
    g_paused = 0;
    g_ended = 0;
    g_req = 1;
}

static void draw(void) {
    pspDebugScreenSetTextColor(0xFF00FFFF);
    if (mode == 0) {
        row(0, "=== MP3 PLAYER PSP ===                    Musicas: %d", tracks.n);
        row(1, "Pasta: %s", music_dir);
        if (playing_idx >= 0 && playing_idx < tracks.n)
            row(2, "%s: %s", g_paused ? "[PAUSADO]" : "[TOCANDO]", tracks.e[playing_idx].name);
        else
            row(2, "[PARADO]");
    } else {
        row(0, "=== ESCOLHER PASTA DAS MUSICAS ===");
        row(1, "Navegando: %s", browse_dir);
        row(2, "Atual: %s", music_dir);
    }
    row(3, "--------------------------------------------------------------------");

    List *l = (mode == 0) ? &tracks : &browse;
    int s = (mode == 0) ? sel : bsel;
    int sc = (mode == 0) ? scroll : bscroll;

    for (int i = 0; i < VISIBLE; i++) {
        int idx = sc + i;
        if (idx < l->n) {
            Entry *e = &l->e[idx];
            int cursor = (idx == s);
            pspDebugScreenSetTextColor(cursor ? 0xFF00FF00 :
                                       (mode == 0 && idx == playing_idx) ? 0xFF00A5FF : 0xFFFFFFFF);
            if (mode == 0)
                row(LIST_ROW + i, "%c%c %03d %s", cursor ? '>' : ' ',
                    idx == playing_idx ? '*' : ' ', idx + 1, e->name);
            else
                row(LIST_ROW + i, "%c %s%s", cursor ? '>' : ' ',
                    e->kind == 2 ? "[DIR] " : "", e->name);
        } else if (mode == 0 && tracks.n == 0 && i == 0) {
            pspDebugScreenSetTextColor(0xFF0000FF);
            row(LIST_ROW + i, "Nenhuma musica .mp3 nesta pasta. Aperte SELECT.");
        } else {
            row(LIST_ROW + i, "%s", "");
        }
    }

    pspDebugScreenSetTextColor(0xFFAAAAAA);
    row(31, "--------------------------------------------------------------------");
    if (mode == 0) {
        row(32, "Cima/Baixo/Analogico: navegar   X: tocar/pausar");
        row(33, "L: anterior   R: proxima   SELECT: escolher pasta");
    } else {
        row(32, "Cima/Baixo/Analogico: navegar   X: entrar/confirmar");
        row(33, "O: subir pasta   SELECT: cancelar");
    }
}

static void move_sel(int *s, int *sc, int n, int dir) {
    if (n <= 0) return;
    *s += dir;
    if (*s < 0) *s = n - 1;
    if (*s >= n) *s = 0;
    if (*s < *sc) *sc = *s;
    if (*s >= *sc + VISIBLE) *sc = *s - VISIBLE + 1;
    if (*sc < 0) *sc = 0;
}

static void change_track(int dir) {
    if (tracks.n <= 0) return;
    int base = (playing_idx >= 0) ? playing_idx : sel;
    int i = base + dir;
    if (i < 0) i = tracks.n - 1;
    if (i >= tracks.n) i = 0;
    sel = i;
    if (sel < scroll) scroll = sel;
    if (sel >= scroll + VISIBLE) scroll = sel - VISIBLE + 1;
    play_track(i);
}

int main(int argc, char *argv[]) {
    setup_callbacks();
    pspDebugScreenInit();

    sceUtilityLoadModule(PSP_MODULE_AV_AVCODEC);
    sceUtilityLoadModule(PSP_MODULE_AV_MP3);
    sceMp3InitResource();

    sceCtrlSetSamplingCycle(0);
    sceCtrlSetSamplingMode(PSP_CTRL_MODE_ANALOG);

    load_cfg();
    rescan_tracks();

    int th = sceKernelCreateThread("player", player_thread, 0x12, 0x10000, 0, NULL);
    if (th >= 0) sceKernelStartThread(th, 0, NULL);

    SceCtrlData pad;
    unsigned int last = 0;
    int lastdir = 0;
    unsigned long long nexttime = 0;
    int dirty = 1;

    while (!g_quit) {
        sceCtrlPeekBufferPositive(&pad, 1);
        unsigned int pressed = pad.Buttons & ~last;
        last = pad.Buttons;

        /* navegacao com repeticao */
        int dir = 0;
        if ((pad.Buttons & PSP_CTRL_UP)   || pad.Ly < 60)  dir = -1;
        if ((pad.Buttons & PSP_CTRL_DOWN) || pad.Ly > 200) dir = 1;
        unsigned long long now = sceKernelGetSystemTimeWide();
        int step = 0;
        if (dir != 0) {
            if (dir != lastdir) { step = dir; nexttime = now + 300000; }
            else if (now >= nexttime) { step = dir; nexttime = now + 80000; }
        }
        lastdir = dir;
        if (step) {
            if (mode == 0) move_sel(&sel, &scroll, tracks.n, step);
            else           move_sel(&bsel, &bscroll, browse.n, step);
            dirty = 1;
        }

        if (mode == 0) {
            if (pressed & PSP_CTRL_CROSS) {
                if (tracks.n > 0) {
                    if (sel == playing_idx && g_playing) g_paused = !g_paused;
                    else play_track(sel);
                    dirty = 1;
                }
            }
            if (pressed & PSP_CTRL_RTRIGGER) { change_track(1);  dirty = 1; }
            if (pressed & PSP_CTRL_LTRIGGER) { change_track(-1); dirty = 1; }
            if (pressed & PSP_CTRL_SELECT) {
                strcpy(browse_dir, music_dir);
                rescan_browse();
                mode = 1;
                dirty = 1;
            }
            if (g_ended) {            /* avanca sozinho para a proxima */
                g_ended = 0;
                change_track(1);
                dirty = 1;
            }
        } else {
            if (pressed & PSP_CTRL_CROSS) {
                Entry *e = &browse.e[bsel];
                if (e->kind == 0) {
                    strcpy(music_dir, browse_dir);
                    save_cfg();
                    g_req = 0;
                    g_paused = 0;
                    rescan_tracks();
                    mode = 0;
                } else if (e->kind == 1) {
                    go_up(browse_dir);
                    rescan_browse();
                } else {
                    char tmp[256];
                    join_path(tmp, sizeof(tmp), browse_dir, e->name);
                    strcpy(browse_dir, tmp);
                    rescan_browse();
                }
                dirty = 1;
            }
            if (pressed & PSP_CTRL_CIRCLE) {
                if (strlen(browse_dir) > 5) { go_up(browse_dir); rescan_browse(); dirty = 1; }
            }
            if (pressed & PSP_CTRL_SELECT) { mode = 0; dirty = 1; }
            if (g_ended) {            /* musica acabou enquanto navega */
                g_ended = 0;
                change_track(1);
            }
        }

        if (dirty) { draw(); dirty = 0; }
        sceDisplayWaitVblankStart();
    }

    sceKernelExitGame();
    return 0;
}
