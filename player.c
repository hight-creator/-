/*
 * BlockNoise Tiny Player
 * FFmpeg(最小構成) + Win32(GDI / waveOut) だけで作った超軽量プレイヤー。
 * Direct3D / libmpv は使わない(GPUドライバが無い最小構成のWindows 10でも動く)。
 */
#define UNICODE
#define _UNICODE
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <mmsystem.h>
#include <stdio.h>
#include <math.h>
#include <string.h>

#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersrc.h>
#include <libavfilter/buffersink.h>
#include <libavutil/opt.h>
#include <libavutil/channel_layout.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>

/* ------------------------------------------------------------------ 共通 */
#define AR_RATE 44100
#define HDR_N 12
#define HDR_BYTES 8192
#define VQN 40
#define VQ_SOFT 12

typedef struct { AVFrame *f; double pts; } VF;

static CRITICAL_SECTION vcs;
static VF vq[VQN];
static int vq_head = 0, vq_cnt = 0;

static AVFormatContext *fmt = NULL;
static AVCodecContext *vctx = NULL, *actx = NULL;
static int vsi = -1, asi = -1;
static AVRational vtb, atb;
static double duration = 0;
static HANDLE hthread = NULL;
static volatile LONG quit_flag = 0;
static int media_open = 0;

/* 制御(メイン→デコードスレッド) */
static volatile LONG req_seq = 0, done_seq = 0;
static volatile double req_t = 0;
static volatile int req_fast = 0;
static volatile int paused = 0;
static volatile double speed = 1.0;
static volatile int vol_pct = 100, muted = 0;
static volatile int gain_dirty = 0;
static volatile int nr_level = 0;
static volatile int rot = 0;
static volatile int drag_fast = 0;
static volatile int eof_flag = 0;
static volatile int show_first = 0;

/* 時計 */
static volatile int a_in_use = 0;
static volatile int a_first_set = 0;
static double a_base = 0;
static double seek_anchor = 0;
static double seek_target = -1e9;
static double clk_base_pts = 0, clk_sys0 = 0;
static DWORD pos0 = 0;
static LARGE_INTEGER qpf;

/* フィルタ */
static AVFilterGraph *vgraph = NULL, *agraph = NULL;
static AVFilterContext *vsrc = NULL, *vsink = NULL, *asrc = NULL, *asink = NULL;
static double applied_gain = -1;

/* 音声出力 */
static HWAVEOUT hwo = NULL;
static WAVEHDR whdr[HDR_N];
static unsigned char wbuf[HDR_N][HDR_BYTES];
static int wused[HDR_N];
static int a_dev_ok = 0;

/* ウィンドウ / UI */
static HWND hwnd;
static int W = 960, H = 600;
static int barvis = 1;
#define NBTN 16
static const int BH_BASE = 92;
static int as_vis = 0;      /* 音ズレ補正の段を表示するか */
static int bar_h(void) { return BH_BASE + (as_vis ? 26 : 0); }
static volatile double av_off = 0.0;   /* 映像を遅らせる量(秒)。正=音を早くする */
static HDC mdc = NULL;
static HBITMAP mbmp = NULL, mold = NULL;
static unsigned char *mbits = NULL;
static int mw = 0, mh = 0;
static HFONT font = NULL;
static volatile int dirty = 1;
static int fullscreen = 0;
static WINDOWPLACEMENT wp_prev;
static LONG style_prev;

static AVFrame *cur = NULL;
static int fit_mode = 0, zoom_mode = 0;
static double zoom = 1.0, zcx = 0, zcy = 0;
static struct SwsContext *sws = NULL;
static int sws_sw, sws_sh, sws_dw, sws_dh, sws_fmt = -1, sws_cs = -1, sws_rng = -1;

static int speeds[109];
static int sp_idx = 99;
static int sp_pending = -1;
static DWORD sp_last = 0;
static int drag = 0;            /* 0なし 1シーク 2速度 3ノイズ除去 */
static double drag_pct = 0;
static DWORD last_seek_tick = 0;
static int nr_drag = -1;
static WCHAR title_name[260] = L"";
static WCHAR cur_path[1024] = L"";
static int repeat_mode = 0;   /* 0 OFF / 1 この動画を繰り返す / 2 自動リピート(同じフォルダの次の動画へ) */
static int open_media(const WCHAR *wpath);

typedef struct { int x, y, w, h; } R;
static R rVid, rSeek, rBtn[NBTN], rSp[3], rSpS, rNrS, rAs[5];
static int btn_w[NBTN];

static const WCHAR *btn_label[NBTN] = {
    L"-30秒", L"-5秒", L"再生/停止", L"+5秒", L"+30秒", L"音量-", L"音量+",
    L"ミュート", L"拡大", L"縮小", L"表示", L"回転", L"全画面", L"ノイズ除去",
    L"リピート", L"音ズレ補正"
};
static const WCHAR *rep_label[3] = { L"リピート OFF", L"リピート 1本", L"リピート 自動" };
static const WCHAR *sp_label[3] = { L"遅く", L"速く", L"等倍" };
static const WCHAR *as_label[5] = { L"早く100", L"早く10", L"遅く10", L"遅く100", L"リセット" };
static const double as_step[5] = { 0.100, 0.010, -0.010, -0.100, 0.0 };

static double now_sec(void)
{
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart / (double)qpf.QuadPart;
}

static void msg(const WCHAR *t)
{
    MessageBoxW(hwnd, t, L"BlockNoise Tiny Player", MB_OK | MB_ICONERROR);
}

/* ------------------------------------------------------------------ 音声出力 */
static DWORD wave_pos(void)
{
    MMTIME t;
    if (!hwo) return 0;
    memset(&t, 0, sizeof(t));
    t.wType = TIME_SAMPLES;
    if (waveOutGetPosition(hwo, &t, sizeof(t)) != MMSYSERR_NOERROR) return 0;
    if (t.wType == TIME_SAMPLES) return t.u.sample;
    if (t.wType == TIME_BYTES) return t.u.cb / 4;
    return 0;
}

static int wave_open(void)
{
    WAVEFORMATEX f;
    int i;
    memset(&f, 0, sizeof(f));
    f.wFormatTag = WAVE_FORMAT_PCM;
    f.nChannels = 2;
    f.nSamplesPerSec = AR_RATE;
    f.wBitsPerSample = 16;
    f.nBlockAlign = 4;
    f.nAvgBytesPerSec = AR_RATE * 4;
    if (waveOutOpen(&hwo, WAVE_MAPPER, &f, 0, 0, CALLBACK_NULL) != MMSYSERR_NOERROR) {
        hwo = NULL;
        return 0;
    }
    for (i = 0; i < HDR_N; i++) {
        memset(&whdr[i], 0, sizeof(WAVEHDR));
        wused[i] = 0;
    }
    return 1;
}

/* デコード済みPCMを貯めるFIFO(waveOutのヘッダが空くのを待ってデコードを止めないため) */
#define FIFO_BYTES (1 << 20)
static unsigned char fifo[FIFO_BYTES];
static int fifo_head = 0, fifo_cnt = 0;
static CRITICAL_SECTION fcs, wcs;

/* 無音区間(音声が無い部分)は、実データを持たず「ここに○バイトの無音を挟む」という印だけを持つ */
typedef struct { long long at; int bytes; } Gap;
#define GAPN 32
static Gap gaps[GAPN];
static int gap_head = 0, gap_cnt = 0;
static long long pushed_total = 0, pumped_total = 0;

static int fifo_count(void)
{
    int n, i;
    EnterCriticalSection(&fcs);
    n = fifo_cnt;
    for (i = 0; i < gap_cnt; i++) n += gaps[(gap_head + i) % GAPN].bytes;
    LeaveCriticalSection(&fcs);
    return n;
}

static void fifo_clear(void)
{
    EnterCriticalSection(&fcs);
    fifo_head = 0;
    fifo_cnt = 0;
    gap_head = 0;
    gap_cnt = 0;
    pushed_total = 0;
    pumped_total = 0;
    LeaveCriticalSection(&fcs);
}

/* 音声の無い時間(実時間の秒)を、無音として挟む */
static void wave_push_silence(double secs)
{
    int bytes = (int)(secs * AR_RATE) * 4;
    if (bytes <= 0) return;
    EnterCriticalSection(&fcs);
    if (gap_cnt > 0 && gaps[(gap_head + gap_cnt - 1) % GAPN].at == pushed_total) {
        gaps[(gap_head + gap_cnt - 1) % GAPN].bytes += bytes;
    } else if (gap_cnt < GAPN) {
        gaps[(gap_head + gap_cnt) % GAPN].at = pushed_total;
        gaps[(gap_head + gap_cnt) % GAPN].bytes = bytes;
        gap_cnt++;
    }
    LeaveCriticalSection(&fcs);
}

/* waveOutへ流す(メインスレッドから定期的に呼ぶ。待たない) */
static void wave_pump(void)
{
    int i;
    if (!hwo) return;
    EnterCriticalSection(&wcs);
    for (;;) {
        int n = 0, slot = -1, k, from_gap = 0;
        for (i = 0; i < HDR_N; i++) {
            if (!wused[i]) { slot = i; break; }
            if (whdr[i].dwFlags & WHDR_DONE) {
                waveOutUnprepareHeader(hwo, &whdr[i], sizeof(WAVEHDR));
                wused[i] = 0;
                slot = i;
                break;
            }
        }
        if (slot < 0) break;
        EnterCriticalSection(&fcs);
        if (gap_cnt > 0 && gaps[gap_head].at == pumped_total) {
            /* 無音を出す */
            n = gaps[gap_head].bytes;
            if (n > HDR_BYTES) n = HDR_BYTES;
            memset(wbuf[slot], 0, n);
            gaps[gap_head].bytes -= n;
            if (gaps[gap_head].bytes <= 0) {
                gap_head = (gap_head + 1) % GAPN;
                gap_cnt--;
            }
            from_gap = 1;
        } else {
            long long limit = (gap_cnt > 0) ? gaps[gap_head].at - pumped_total : 0x7fffffffLL;
            n = fifo_cnt;
            if (n > HDR_BYTES) n = HDR_BYTES;
            if (n > limit) n = (int)limit;
            /* 端数は次回に回す(ただし終端・無音の直前は出し切る) */
            if (n > 0 && n < HDR_BYTES && !eof_flag && limit == 0x7fffffffLL) n = 0;
            n &= ~3;
            if (n > 0) {
                for (k = 0; k < n; k++)
                    wbuf[slot][k] = fifo[(fifo_head + k) % FIFO_BYTES];
                fifo_head = (fifo_head + n) % FIFO_BYTES;
                fifo_cnt -= n;
                pumped_total += n;
            }
        }
        LeaveCriticalSection(&fcs);
        (void)from_gap;
        if (n <= 0) break;
        memset(&whdr[slot], 0, sizeof(WAVEHDR));
        whdr[slot].lpData = (LPSTR)wbuf[slot];
        whdr[slot].dwBufferLength = n;
        waveOutPrepareHeader(hwo, &whdr[slot], sizeof(WAVEHDR));
        waveOutWrite(hwo, &whdr[slot], sizeof(WAVEHDR));
        wused[slot] = 1;
    }
    LeaveCriticalSection(&wcs);
}

/* 音声の出力が空(これ以上流すものが無い)か */
static int wave_idle(void)
{
    int i, idle = 1;
    if (!hwo) return 1;
    EnterCriticalSection(&wcs);
    for (i = 0; i < HDR_N; i++)
        if (wused[i] && !(whdr[i].dwFlags & WHDR_DONE)) { idle = 0; break; }
    LeaveCriticalSection(&wcs);
    if (idle && fifo_count() > 0) idle = 0;
    return idle;
}

static void wave_reset(void)
{
    int i;
    if (!hwo) return;
    EnterCriticalSection(&wcs);
    waveOutReset(hwo);
    for (i = 0; i < HDR_N; i++) {
        if (wused[i]) {
            waveOutUnprepareHeader(hwo, &whdr[i], sizeof(WAVEHDR));
            wused[i] = 0;
        }
    }
    fifo_clear();
    if (paused) waveOutPause(hwo); else waveOutRestart(hwo);
    LeaveCriticalSection(&wcs);
}

static void wave_close(void)
{
    int i;
    if (!hwo) return;
    EnterCriticalSection(&wcs);
    waveOutReset(hwo);
    for (i = 0; i < HDR_N; i++)
        if (wused[i]) {
            waveOutUnprepareHeader(hwo, &whdr[i], sizeof(WAVEHDR));
            wused[i] = 0;
        }
    waveOutClose(hwo);
    hwo = NULL;
    fifo_clear();
    LeaveCriticalSection(&wcs);
}

/* デコード済みPCMをFIFOへ(FIFOが満杯のときだけ待つ) */
static void wave_push(const unsigned char *data, int bytes)
{
    while (bytes > 0) {
        int n, k;
        EnterCriticalSection(&fcs);
        n = FIFO_BYTES - fifo_cnt;
        if (n > bytes) n = bytes;
        for (k = 0; k < n; k++)
            fifo[(fifo_head + fifo_cnt + k) % FIFO_BYTES] = data[k];
        fifo_cnt += n;
        pushed_total += n;
        LeaveCriticalSection(&fcs);
        data += n;
        bytes -= n;
        if (bytes > 0) {
            if (quit_flag || req_seq != done_seq) return;
            Sleep(4);
        }
    }
}

/* ------------------------------------------------------------------ 時計 */
/* システム時計(音声が無いとき・音声が無い区間で映像を進める) */
static double sys_clock(void)
{
    double dt;
    if (paused) return clk_base_pts;
    dt = now_sec() - clk_sys0;
    if (dt < 0) dt = 0;
    return clk_base_pts + dt * speed;
}

static double idle_since = -1;
static double seek_wall = 0;

static double get_clock(void)
{
    if (req_seq != done_seq) return req_t;
    if (a_in_use && a_first_set) {
        double ac = a_base + (double)(DWORD)(wave_pos() - pos0) / (double)AR_RATE * speed;
        /* 音声が最後まで流れ終わった/途切れたら、システム時計に切り替えて映像を進める */
        if (!paused && wave_idle()) {
            double n = now_sec();
            if (idle_since < 0) idle_since = n;
            else if (n - idle_since > 0.4) {
                clk_base_pts = ac;
                clk_sys0 = n;
                a_first_set = 0;
                idle_since = -1;
            }
        } else {
            idle_since = -1;
        }
        return ac;
    }
    return sys_clock();
}

static void set_paused(int p)
{
    if (p == paused) return;
    if (p) clk_base_pts = get_clock();
    else clk_sys0 = now_sec();
    paused = p;
    if (hwo) {
        if (p) waveOutPause(hwo); else waveOutRestart(hwo);
    }
    dirty = 1;
}

static void request_seek(double t, int fast)
{
    if (t < 0) t = 0;
    if (duration > 0 && t > duration) t = duration;
    req_t = t;
    req_fast = fast;
    InterlockedIncrement(&req_seq);
    dirty = 1;
}

/* ------------------------------------------------------------------ フィルタ */
static const char *nr_chain(int level)
{
    switch (level) {
    case 1: return "vaguedenoiser=threshold=1.5";
    case 2: return "vaguedenoiser=threshold=3";
    case 3: return "deblock=filter=weak:block=8,vaguedenoiser=threshold=3";
    case 4: return "deblock=filter=strong:block=8,vaguedenoiser=threshold=4,atadenoise=s=5";
    case 5: return "deblock=filter=strong:block=8,vaguedenoiser=threshold=5,atadenoise=s=7";
    case 6: return "deblock=filter=strong:block=4,deblock=filter=strong:block=8,vaguedenoiser=threshold=6,atadenoise=s=9";
    default: return "";
    }
}

static int parse_graph(AVFilterGraph *g, AVFilterContext *src, AVFilterContext *sink, const char *chain)
{
    AVFilterInOut *in = avfilter_inout_alloc(), *out = avfilter_inout_alloc();
    int r;
    if (!in || !out) {
        avfilter_inout_free(&in);
        avfilter_inout_free(&out);
        return -1;
    }
    out->name = av_strdup("in");
    out->filter_ctx = src;
    out->pad_idx = 0;
    out->next = NULL;
    in->name = av_strdup("out");
    in->filter_ctx = sink;
    in->pad_idx = 0;
    in->next = NULL;
    r = avfilter_graph_parse_ptr(g, chain, &in, &out, NULL);
    avfilter_inout_free(&in);
    avfilter_inout_free(&out);
    if (r < 0) return r;
    return avfilter_graph_config(g, NULL);
}

static void free_vgraph(void)
{
    if (vgraph) avfilter_graph_free(&vgraph);
    vsrc = vsink = NULL;
}

static void free_agraph(void)
{
    if (agraph) avfilter_graph_free(&agraph);
    asrc = asink = NULL;
}

static int build_vgraph_level(int level)
{
    char args[512], chain[1024];
    const char *nr = nr_chain(level);
    const char *rt;
    int r, rr = rot;
    AVRational tb = vtb;

    free_vgraph();
    vgraph = avfilter_graph_alloc();
    if (!vgraph) return -1;
    if (tb.num <= 0 || tb.den <= 0) { tb.num = 1; tb.den = 1000; }
    snprintf(args, sizeof(args),
             "video_size=%dx%d:pix_fmt=%d:time_base=%d/%d:pixel_aspect=1/1",
             vctx->width, vctx->height, (int)vctx->pix_fmt, tb.num, tb.den);
    r = avfilter_graph_create_filter(&vsrc, avfilter_get_by_name("buffer"), "in", args, NULL, vgraph);
    if (r < 0) return r;
    r = avfilter_graph_create_filter(&vsink, avfilter_get_by_name("buffersink"), "out", NULL, NULL, vgraph);
    if (r < 0) return r;
    rt = "";
    if (rr == 90) rt = "transpose=1";
    else if (rr == 180) rt = "hflip,vflip";
    else if (rr == 270) rt = "transpose=2";
    chain[0] = 0;
    if (nr[0]) { strcat(chain, nr); strcat(chain, ","); }
    if (rt[0]) { strcat(chain, rt); strcat(chain, ","); }
    strcat(chain, "format=pix_fmts=yuv420p");
    return parse_graph(vgraph, vsrc, vsink, chain);
}

/* 失敗したら弱い段階へ下げる */
static void build_vgraph(void)
{
    int lv = nr_level;
    while (build_vgraph_level(lv) < 0) {
        if (lv <= 0) { free_vgraph(); return; }
        lv--;
    }
    if (lv != nr_level) nr_level = lv;
}

static void build_agraph(void)
{
    char args[512], layout[128], chain[1024], tmp[64];
    AVChannelLayout cl;
    double f = speed;
    double g;
    int r;

    free_agraph();
    if (!actx || !a_in_use) return;
    agraph = avfilter_graph_alloc();
    if (!agraph) return;
    if (actx->ch_layout.order == AV_CHANNEL_ORDER_UNSPEC || actx->ch_layout.nb_channels <= 0) {
        av_channel_layout_default(&cl, actx->ch_layout.nb_channels > 0 ? actx->ch_layout.nb_channels : 2);
    } else {
        av_channel_layout_copy(&cl, &actx->ch_layout);
    }
    av_channel_layout_describe(&cl, layout, sizeof(layout));
    av_channel_layout_uninit(&cl);
    snprintf(args, sizeof(args),
             "time_base=1/%d:sample_rate=%d:sample_fmt=%s:channel_layout=%s",
             actx->sample_rate, actx->sample_rate,
             av_get_sample_fmt_name(actx->sample_fmt), layout);
    if (avfilter_graph_create_filter(&asrc, avfilter_get_by_name("abuffer"), "in", args, NULL, agraph) < 0 ||
        avfilter_graph_create_filter(&asink, avfilter_get_by_name("abuffersink"), "out", NULL, NULL, agraph) < 0) {
        free_agraph();
        return;
    }
    chain[0] = 0;
    while (f > 2.0001) { strcat(chain, "atempo=2.0,"); f /= 2.0; }
    while (f < 0.4999) { strcat(chain, "atempo=0.5,"); f /= 0.5; }
    if (fabs(f - 1.0) > 0.0005) {
        snprintf(tmp, sizeof(tmp), "atempo=%.5f,", f);
        strcat(chain, tmp);
    }
    g = muted ? 0.0 : vol_pct / 100.0;
    snprintf(tmp, sizeof(tmp), "volume@vg=%.3f,alimiter=level=0:limit=0.97,", g);
    strcat(chain, tmp);
    strcat(chain, "aformat=sample_fmts=s16:sample_rates=44100:channel_layouts=stereo");
    applied_gain = g;
    r = parse_graph(agraph, asrc, asink, chain);
    if (r < 0) free_agraph();
}

static void apply_gain_cmd(void)
{
    char buf[32], resp[64];
    double g = muted ? 0.0 : vol_pct / 100.0;
    if (!agraph) return;
    snprintf(buf, sizeof(buf), "%.3f", g);
    avfilter_graph_send_command(agraph, "volume@vg", "volume", buf, resp, sizeof(resp), 0);
    applied_gain = g;
}

/* ------------------------------------------------------------------ デコードスレッド */
static void vq_clear(void)
{
    EnterCriticalSection(&vcs);
    while (vq_cnt > 0) {
        av_frame_free(&vq[vq_head].f);
        vq_head = (vq_head + 1) % VQN;
        vq_cnt--;
    }
    LeaveCriticalSection(&vcs);
}

static void vq_push(AVFrame *f, double pts)
{
    DWORD t0 = GetTickCount();
    int n;
    /* 通常は待たない(読み込み側で量を調整する)。上限に近いときだけ少し待つ */
    for (;;) {
        EnterCriticalSection(&vcs);
        n = vq_cnt;
        LeaveCriticalSection(&vcs);
        if (n < VQN - 4 || quit_flag || req_seq != done_seq) break;
        if (!paused && GetTickCount() - t0 > 300) break;
        Sleep(3);
    }
    EnterCriticalSection(&vcs);
    if (vq_cnt >= VQN - 1) {
        av_frame_free(&vq[vq_head].f);
        vq_head = (vq_head + 1) % VQN;
        vq_cnt--;
    }
    vq[(vq_head + vq_cnt) % VQN].f = f;
    vq[(vq_head + vq_cnt) % VQN].pts = pts;
    vq_cnt++;
    LeaveCriticalSection(&vcs);
}

static void feed_video_frame(AVFrame *vf, double last_pts_hint)
{
    AVFrame *out;
    int r;
    (void)last_pts_hint;
    if (!vsrc) return;
    r = av_buffersrc_add_frame_flags(vsrc, vf, 0);
    if (r < 0) return;
    for (;;) {
        out = av_frame_alloc();
        if (!out) return;
        r = av_buffersink_get_frame(vsink, out);
        if (r < 0) {
            av_frame_free(&out);
            return;
        }
        {
            AVRational otb = av_buffersink_get_time_base(vsink);
            double p = (out->pts == AV_NOPTS_VALUE) ? 0.0 : out->pts * av_q2d(otb);
            vq_push(out, p);
        }
    }
}

static double v_last_pts = 0;

static void handle_video(AVPacket *pkt)
{
    AVFrame *vf;
    if (!vctx) return;
    if (avcodec_send_packet(vctx, pkt) < 0) return;
    vf = av_frame_alloc();
    while (avcodec_receive_frame(vctx, vf) >= 0) {
        int64_t ts = vf->best_effort_timestamp;
        double pts;
        if (ts == AV_NOPTS_VALUE) pts = v_last_pts + 0.033;
        else pts = ts * av_q2d(vtb);
        v_last_pts = pts;
        if (seek_target > -1e8 && pts < seek_target - 0.0005) {
            av_frame_unref(vf);
            continue;
        }
        if (ts != AV_NOPTS_VALUE) vf->pts = ts;
        else vf->pts = (int64_t)(pts / av_q2d(vtb));
        feed_video_frame(vf, pts);
        av_frame_unref(vf);
        if (req_seq != done_seq || quit_flag) break;
    }
    av_frame_free(&vf);
}

static double a_run_pts = 0;

static void handle_audio(AVPacket *pkt)
{
    AVFrame *af, *out;
    if (!actx || !a_in_use || drag_fast) return;
    if (avcodec_send_packet(actx, pkt) < 0) return;
    af = av_frame_alloc();
    while (avcodec_receive_frame(actx, af) >= 0) {
        double pts, dur, prev_end;
        if (af->pts == AV_NOPTS_VALUE) pts = a_run_pts;
        else pts = af->pts * av_q2d(atb);
        dur = (double)af->nb_samples / (double)af->sample_rate;
        prev_end = a_run_pts;
        a_run_pts = pts + dur;
        if (gain_dirty) {
            gain_dirty = 0;
            apply_gain_cmd();
        }
        if (seek_target > -1e8 && pts + dur < seek_target - 0.001) {
            av_frame_unref(af);
            continue;
        }
        if (!agraph) { av_frame_unref(af); continue; }
        if (!a_first_set) {
            /* 音声の開始位置。いまの再生位置より後に始まる(=それまで音声が無い)なら、その間は無音で埋める */
            double anchor = sys_clock();
            if (pts + dur < anchor - 0.02) {      /* 再生位置より前の音は捨てる */
                av_frame_unref(af);
                continue;
            }
            if (pts - anchor > 0.02) {
                wave_push_silence((pts - anchor) / speed);
                a_base = anchor;
            } else {
                a_base = pts;
            }
            pos0 = wave_pos();
            idle_since = -1;
            a_first_set = 1;
        } else if (pts - prev_end > 0.05) {
            /* 途中に音声が無い区間がある */
            wave_push_silence((pts - prev_end) / speed);
        }
        if (av_buffersrc_add_frame_flags(asrc, af, 0) >= 0) {
            for (;;) {
                out = av_frame_alloc();
                if (!out) break;
                if (av_buffersink_get_frame(asink, out) < 0) {
                    av_frame_free(&out);
                    break;
                }
                if (hwo) wave_push(out->data[0], out->nb_samples * 4);
                av_frame_free(&out);
            }
        }
        av_frame_unref(af);
        if (req_seq != done_seq || quit_flag) break;
    }
    av_frame_free(&af);
}

static void do_seek(void)
{
    LONG seq = req_seq;
    double t = req_t;
    int fast = req_fast;

    seek_anchor = t;
    av_seek_frame(fmt, -1, (int64_t)(t * AV_TIME_BASE), AVSEEK_FLAG_BACKWARD);
    if (vctx) avcodec_flush_buffers(vctx);
    if (actx) avcodec_flush_buffers(actx);
    vq_clear();

    a_in_use = (a_dev_ok && asi >= 0 && speed >= 0.1 && speed <= 4.0) ? 1 : 0;
    if (hwo) wave_reset();
    pos0 = wave_pos();
    a_first_set = 0;
    a_run_pts = t;
    v_last_pts = t;
    seek_target = fast ? -1e9 : t;
    eof_flag = 0;
    show_first = 1;
    clk_base_pts = t;
    clk_sys0 = now_sec() + (a_in_use ? 0.35 : 0.0);   /* 音声の開始を少し待つ */
    idle_since = -1;
    seek_wall = now_sec();
    gain_dirty = 0;
    build_vgraph();
    build_agraph();
    done_seq = seq;
    dirty = 1;
}

static DWORD WINAPI decode_thread(LPVOID p)
{
    AVPacket *pkt = av_packet_alloc();
    (void)p;
    while (!quit_flag) {
        int r;
        if (req_seq != done_seq) {
            do_seek();
            continue;
        }
        if (eof_flag) {
            Sleep(10);
            continue;
        }
        /* 映像・音声のどちらかが足りなければ読み進める。両方十分なときだけ休む */
        {
            int need_v, need_a;
            EnterCriticalSection(&vcs);
            need_v = (vq_cnt < VQ_SOFT);
            LeaveCriticalSection(&vcs);
            need_a = a_in_use && (a_first_set ? (fifo_count() < AR_RATE * 4 * 2) : (now_sec() - seek_wall < 1.0));
            if (!need_v && !need_a) {
                Sleep(4);
                continue;
            }
        }
        r = av_read_frame(fmt, pkt);
        if (r < 0) {
            /* 映像の残りを吐き出す */
            if (vctx && avcodec_send_packet(vctx, NULL) >= 0) {
                AVFrame *vf = av_frame_alloc();
                while (avcodec_receive_frame(vctx, vf) >= 0) {
                    int64_t ts = vf->best_effort_timestamp;
                    if (ts != AV_NOPTS_VALUE) {
                        vf->pts = ts;
                        feed_video_frame(vf, 0);
                    }
                    av_frame_unref(vf);
                    if (req_seq != done_seq || quit_flag) break;
                }
                av_frame_free(&vf);
            }
            eof_flag = 1;
            continue;
        }
        if (pkt->stream_index == vsi) handle_video(pkt);
        else if (pkt->stream_index == asi) handle_audio(pkt);
        av_packet_unref(pkt);
    }
    av_packet_free(&pkt);
    return 0;
}

/* ------------------------------------------------------------------ メディア開閉 */
static void close_media(void)
{
    if (!media_open) return;
    InterlockedExchange(&quit_flag, 1);
    if (hthread) {
        WaitForSingleObject(hthread, 5000);
        CloseHandle(hthread);
        hthread = NULL;
    }
    wave_close();
    vq_clear();
    free_vgraph();
    free_agraph();
    if (cur) av_frame_free(&cur);
    if (vctx) avcodec_free_context(&vctx);
    if (actx) avcodec_free_context(&actx);
    if (fmt) avformat_close_input(&fmt);
    if (sws) { sws_freeContext(sws); sws = NULL; }
    vsi = asi = -1;
    media_open = 0;
}

static int open_codec(int idx, AVCodecContext **ctx, int video)
{
    AVStream *st = fmt->streams[idx];
    const AVCodec *c = avcodec_find_decoder(st->codecpar->codec_id);
    AVCodecContext *x;
    if (!c) return -1;
    x = avcodec_alloc_context3(c);
    if (!x) return -1;
    if (avcodec_parameters_to_context(x, st->codecpar) < 0) {
        avcodec_free_context(&x);
        return -1;
    }
    if (video) {
        SYSTEM_INFO si;
        GetSystemInfo(&si);
        x->thread_count = si.dwNumberOfProcessors > 4 ? 4 : (int)si.dwNumberOfProcessors;
        if (x->thread_count < 1) x->thread_count = 1;
        x->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;
        /* ブロックノイズ対策: ループフィルタ等を省略しない */
        x->skip_loop_filter = AVDISCARD_NONE;
        x->skip_idct = AVDISCARD_NONE;
        x->skip_frame = AVDISCARD_NONE;
        x->flags2 &= ~AV_CODEC_FLAG2_FAST;
    }
    if (avcodec_open2(x, c, NULL) < 0) {
        avcodec_free_context(&x);
        return -1;
    }
    *ctx = x;
    return 0;
}

static int open_media(const WCHAR *wpath)
{
    char path[1024];
    const WCHAR *base;
    int i, best;

    close_media();
    WideCharToMultiByte(CP_UTF8, 0, wpath, -1, path, sizeof(path), NULL, NULL);
    if (avformat_open_input(&fmt, path, NULL, NULL) < 0) {
        msg(L"ファイルを開けませんでした。");
        fmt = NULL;
        return 0;
    }
    avformat_find_stream_info(fmt, NULL);
    best = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
    if (best < 0) {
        msg(L"映像が見つかりませんでした。");
        avformat_close_input(&fmt);
        return 0;
    }
    vsi = best;
    vtb = fmt->streams[vsi]->time_base;
    if (open_codec(vsi, &vctx, 1) < 0) {
        msg(L"この映像の形式には対応していません(H.264 / HEVC / VP9 のみ)。");
        avformat_close_input(&fmt);
        return 0;
    }
    asi = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, vsi, NULL, 0);
    if (asi >= 0) {
        atb = fmt->streams[asi]->time_base;
        if (open_codec(asi, &actx, 0) < 0) {
            asi = -1;
            actx = NULL;
        }
    }
    for (i = 0; i < (int)fmt->nb_streams; i++)
        if (i != vsi && i != asi) fmt->streams[i]->discard = AVDISCARD_ALL;

    duration = fmt->duration > 0 ? fmt->duration / (double)AV_TIME_BASE : 0;
    a_dev_ok = 0;
    if (asi >= 0) a_dev_ok = wave_open();

    InterlockedExchange(&quit_flag, 0);
    req_seq = done_seq = 0;
    paused = 0;
    zoom = 1.0;
    zcx = vctx->width / 2.0;
    zcy = vctx->height / 2.0;
    if (rot == 90 || rot == 270) { zcx = vctx->height / 2.0; zcy = vctx->width / 2.0; }
    media_open = 1;
    base = wcsrchr(wpath, L'\\');
    base = base ? base + 1 : wpath;
    wcsncpy(cur_path, wpath, 1023);
    cur_path[1023] = 0;
    _snwprintf(title_name, 260, L"%ls - BlockNoise Tiny Player", base);
    SetWindowTextW(hwnd, title_name);
    request_seek(0, 0);
    hthread = CreateThread(NULL, 0, decode_thread, NULL, 0, NULL);
    dirty = 1;
    return 1;
}

/* ------------------------------------------------------------------ 表示 */
static void ensure_dib(void)
{
    BITMAPINFO bi;
    HDC wdc;
    if (mdc && mw == W && mh == H) return;
    if (mdc) {
        SelectObject(mdc, mold);
        DeleteObject(mbmp);
        DeleteDC(mdc);
        mdc = NULL;
    }
    if (W < 1 || H < 1) return;
    memset(&bi, 0, sizeof(bi));
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = W;
    bi.bmiHeader.biHeight = -H;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    wdc = GetDC(hwnd);
    mdc = CreateCompatibleDC(wdc);
    mbmp = CreateDIBSection(wdc, &bi, DIB_RGB_COLORS, (void **)&mbits, NULL, 0);
    ReleaseDC(hwnd, wdc);
    mold = (HBITMAP)SelectObject(mdc, mbmp);
    mw = W;
    mh = H;
    SetBkMode(mdc, TRANSPARENT);
    if (font) SelectObject(mdc, font);
}

static void layout(void)
{
    int bar = barvis ? bar_h() : 0;
    int y0 = H - bar, i, y2, x, tot = 0;
    rVid.x = 0; rVid.y = 0; rVid.w = W; rVid.h = H - bar;
    if (rVid.h < 1) rVid.h = 1;
    rSeek.x = 10; rSeek.y = y0 + 3; rSeek.w = W - 20; rSeek.h = 12;
    /* ボタン幅は文字数に比例させる */
    for (i = 0; i < NBTN; i++) {
        int n = (int)wcslen(i == 14 ? rep_label[repeat_mode] : btn_label[i]);
        btn_w[i] = n + 2;
        tot += btn_w[i];
    }
    x = 0;
    for (i = 0; i < NBTN; i++) {
        int w = (int)((double)W * btn_w[i] / tot);
        rBtn[i].x = x + 1; rBtn[i].y = y0 + 36; rBtn[i].w = w - 2; rBtn[i].h = 26;
        x += w;
    }
    y2 = y0 + 65;
    for (i = 0; i < 3; i++) {
        rSp[i].x = 4 + i * 56; rSp[i].y = y2; rSp[i].w = 52; rSp[i].h = 24;
    }
    rSpS.x = 3 * 56 + 14; rSpS.y = y2 + 2; rSpS.w = W / 2 - rSpS.x - 16; rSpS.h = 20;
    rNrS.x = W / 2 + 70; rNrS.y = y2 + 2; rNrS.w = W - rNrS.x - 20; rNrS.h = 20;
    for (i = 0; i < 5; i++) {
        rAs[i].x = 84 + i * 62; rAs[i].y = y0 + 92; rAs[i].w = 58; rAs[i].h = 22;
    }
    if (rSpS.w < 20) rSpS.w = 20;
    if (rNrS.w < 20) rNrS.w = 20;
}

static int in_r(const R *r, int x, int y)
{
    return x >= r->x && x < r->x + r->w && y >= r->y && y < r->y + r->h;
}

static void fillr(int x, int y, int w, int h, COLORREF c)
{
    RECT r;
    HBRUSH b = CreateSolidBrush(c);
    r.left = x; r.top = y; r.right = x + w; r.bottom = y + h;
    FillRect(mdc, &r, b);
    DeleteObject(b);
}

static void textc(const WCHAR *s, int x, int y, int w, int h, UINT fl)
{
    RECT r;
    r.left = x; r.top = y; r.right = x + w; r.bottom = y + h;
    DrawTextW(mdc, s, -1, &r, fl | DT_SINGLELINE | DT_VCENTER);
}

static void draw_button(const R *r, const WCHAR *s, int active)
{
    fillr(r->x, r->y, r->w, r->h, active ? RGB(40, 110, 180) : RGB(62, 62, 74));
    SetTextColor(mdc, RGB(240, 240, 240));
    textc(s, r->x, r->y, r->w, r->h, DT_CENTER);
}

static double seek_frac(void)
{
    double t;
    if (drag == 1) return drag_pct;
    t = get_clock();
    if (duration <= 0) return 0;
    t /= duration;
    if (t < 0) t = 0;
    if (t > 1) t = 1;
    return t;
}

static void fmt_time(WCHAR *b, int n, double t)
{
    int s = (int)t;
    if (s < 0) s = 0;
    if (s >= 3600) _snwprintf(b, n, L"%d:%02d:%02d", s / 3600, (s / 60) % 60, s % 60);
    else _snwprintf(b, n, L"%02d:%02d", s / 60, s % 60);
}

static void draw_bar(void)
{
    int bar = barvis ? bar_h() : 0, y0 = H - bar, i, x;
    WCHAR info[256], a[32], b[32];
    static const WCHAR *nrname[7] = { L"OFF", L"1", L"2", L"3", L"4", L"5", L"6" };
    double f;
    if (!barvis) return;
    fillr(0, y0, W, bar, RGB(28, 28, 32));
    /* シーク */
    fillr(rSeek.x, rSeek.y + 3, rSeek.w, 6, RGB(80, 80, 90));
    f = seek_frac();
    fillr(rSeek.x, rSeek.y + 3, (int)(rSeek.w * f), 6, RGB(60, 140, 220));
    x = rSeek.x + (int)(rSeek.w * f);
    fillr(x - 4, rSeek.y, 8, 12, RGB(245, 245, 245));
    /* 情報 */
    fmt_time(a, 32, drag == 1 ? drag_pct * duration : get_clock());
    fmt_time(b, 32, duration);
    _snwprintf(info, 256, L"%ls / %ls   音量 %d%%%ls   速度 %d%%   回転 %d度   拡大 %.2f倍   ノイズ除去 %ls",
               a, b, vol_pct, muted ? L"(ミュート)" : L"", speeds[sp_idx], rot, zoom,
               nrname[(drag == 3 && nr_drag >= 0) ? nr_drag : nr_level]);
    SetTextColor(mdc, RGB(220, 220, 225));
    textc(info, 10, y0 + 16, W - 20, 18, DT_LEFT);
    /* ボタン */
    for (i = 0; i < NBTN; i++) {
        int act = 0;
        if (i == 7) act = muted;
        if (i == 8) act = (zoom_mode == 1);
        if (i == 9) act = (zoom_mode == 2);
        if (i == 13) act = (nr_level > 0);
        if (i == 14) act = (repeat_mode != 0);
        if (i == 15) act = as_vis;
        draw_button(&rBtn[i], i == 14 ? rep_label[repeat_mode] : btn_label[i], act);
    }
    for (i = 0; i < 3; i++) draw_button(&rSp[i], sp_label[i], 0);
    /* 速度スライダー */
    fillr(rSpS.x, rSpS.y + 7, rSpS.w, 6, RGB(80, 80, 90));
    x = rSpS.x + (int)((double)rSpS.w * sp_idx / 108.0);
    fillr(x - 4, rSpS.y, 8, rSpS.h, RGB(245, 245, 245));
    /* ノイズ除去スライダー */
    SetTextColor(mdc, RGB(200, 200, 205));
    textc(L"ノイズ除去", rNrS.x - 70, rNrS.y, 68, rNrS.h, DT_RIGHT);
    fillr(rNrS.x, rNrS.y + 7, rNrS.w, 6, RGB(80, 80, 90));
    for (i = 0; i < 7; i++)
        fillr(rNrS.x + (int)((double)rNrS.w * i / 6.0) - 1, rNrS.y + 3, 2, 14, RGB(130, 130, 140));
    i = (drag == 3 && nr_drag >= 0) ? nr_drag : nr_level;
    x = rNrS.x + (int)((double)rNrS.w * i / 6.0);
    fillr(x - 4, rNrS.y, 8, rNrS.h, RGB(245, 245, 245));
    /* 音ズレ補正(映像の表示タイミングだけをずらす。音声・映像のデータは変えない) */
    if (as_vis) {
        WCHAR t[96];
        int ms = (int)floor(av_off * 1000.0 + (av_off >= 0 ? 0.5 : -0.5));
        SetTextColor(mdc, RGB(200, 200, 205));
        textc(L"音ズレ補正", 8, y0 + 92, 76, 22, DT_LEFT);
        for (i = 0; i < 5; i++) draw_button(&rAs[i], as_label[i], 0);
        if (ms == 0) _snwprintf(t, 96, L"補正なし");
        else _snwprintf(t, 96, L"音を%ls %dms", ms > 0 ? L"早く" : L"遅く", ms > 0 ? ms : -ms);
        SetTextColor(mdc, RGB(240, 220, 120));
        textc(t, 84 + 5 * 62 + 6, y0 + 92, 240, 22, DT_LEFT);
    }
}

static void view_params(int fw, int fh, double *kx, double *ky)
{
    double aw = rVid.w, ah = rVid.h;
    if (fit_mode == 2) { *kx = aw / fw; *ky = ah / fh; }
    else {
        double a = aw / fw, b = ah / fh;
        double k = (fit_mode == 0) ? (a < b ? a : b) : (a > b ? a : b);
        *kx = *ky = k;
    }
}

static void render_video(void)
{
    int fw, fh, ix0, iy0, ix1, iy1, dx, dy, dw, dh, i;
    double kx, ky, hw, hh, sx0, sx1, sy0, sy1;
    const uint8_t *src[4];
    int sls[4];
    uint8_t *dst[4];
    int dls[4];
    int cs, rng;
    const int *tab;

    /* 背景を黒に */
    for (i = 0; i < rVid.h; i++) memset(mbits + (size_t)i * W * 4, 0, (size_t)W * 4);
    if (!cur) return;
    fw = cur->width;
    fh = cur->height;
    if (fw < 2 || fh < 2) return;
    view_params(fw, fh, &kx, &ky);
    hw = rVid.w / (2.0 * kx * zoom);
    hh = rVid.h / (2.0 * ky * zoom);
    sx0 = zcx - hw; sx1 = zcx + hw;
    sy0 = zcy - hh; sy1 = zcy + hh;
    if (sx0 < 0) sx0 = 0;
    if (sy0 < 0) sy0 = 0;
    if (sx1 > fw) sx1 = fw;
    if (sy1 > fh) sy1 = fh;
    if (sx1 - sx0 < 2 || sy1 - sy0 < 2) return;
    ix0 = ((int)floor(sx0)) & ~1;
    iy0 = ((int)floor(sy0)) & ~1;
    ix1 = ((int)ceil(sx1) + 1) & ~1;
    iy1 = ((int)ceil(sy1) + 1) & ~1;
    if (ix1 > fw) ix1 = fw;
    if (iy1 > fh) iy1 = fh;
    if (ix1 - ix0 < 2 || iy1 - iy0 < 2) return;
    dx = (int)floor(rVid.w / 2.0 + (ix0 - zcx) * kx * zoom + 0.5);
    dy = (int)floor(rVid.h / 2.0 + (iy0 - zcy) * ky * zoom + 0.5);
    dw = (int)floor((ix1 - ix0) * kx * zoom + 0.5);
    dh = (int)floor((iy1 - iy0) * ky * zoom + 0.5);
    if (dx < 0) dx = 0;
    if (dy < 0) dy = 0;
    if (dw > rVid.w - dx) dw = rVid.w - dx;
    if (dh > rVid.h - dy) dh = rVid.h - dy;
    if (dw < 1 || dh < 1) return;

    cs = cur->colorspace;
    if (cs == AVCOL_SPC_BT709) cs = SWS_CS_ITU709;
    else if (cs == AVCOL_SPC_BT470BG || cs == AVCOL_SPC_SMPTE170M) cs = SWS_CS_ITU601;
    else cs = (fh >= 720 || fw >= 1280) ? SWS_CS_ITU709 : SWS_CS_ITU601;
    rng = (cur->color_range == AVCOL_RANGE_JPEG) ? 1 : 0;

    sws = sws_getCachedContext(sws, ix1 - ix0, iy1 - iy0, AV_PIX_FMT_YUV420P,
                               dw, dh, AV_PIX_FMT_BGRA, SWS_BILINEAR, NULL, NULL, NULL);
    if (!sws) return;
    tab = sws_getCoefficients(cs);
    sws_setColorspaceDetails(sws, tab, rng, sws_getCoefficients(SWS_CS_DEFAULT), 0, 0, 1 << 16, 1 << 16);

    src[0] = cur->data[0] + (size_t)iy0 * cur->linesize[0] + ix0;
    src[1] = cur->data[1] + (size_t)(iy0 / 2) * cur->linesize[1] + ix0 / 2;
    src[2] = cur->data[2] + (size_t)(iy0 / 2) * cur->linesize[2] + ix0 / 2;
    src[3] = NULL;
    sls[0] = cur->linesize[0]; sls[1] = cur->linesize[1]; sls[2] = cur->linesize[2]; sls[3] = 0;
    dst[0] = mbits + (size_t)dy * W * 4 + (size_t)dx * 4;
    dst[1] = dst[2] = dst[3] = NULL;
    dls[0] = W * 4; dls[1] = dls[2] = dls[3] = 0;
    sws_scale(sws, src, sls, 0, iy1 - iy0, dst, dls);
    (void)sws_sw; (void)sws_sh; (void)sws_dw; (void)sws_dh; (void)sws_fmt; (void)sws_cs; (void)sws_rng;
}

static void render(void)
{
    HDC wdc;
    ensure_dib();
    if (!mdc) return;
    layout();
    GdiFlush();
    render_video();
    draw_bar();
    GdiFlush();
    wdc = GetDC(hwnd);
    BitBlt(wdc, 0, 0, W, H, mdc, 0, 0, SRCCOPY);
    ReleaseDC(hwnd, wdc);
    dirty = 0;
}

/* ------------------------------------------------------------------ 操作 */
static void zoom_at(int mx, int my, double factor)
{
    double kx, ky, nz;
    int fw, fh;
    if (!cur) return;
    fw = cur->width; fh = cur->height;
    view_params(fw, fh, &kx, &ky);
    nz = zoom * factor;
    if (nz < 0.125) nz = 0.125;
    if (nz > 64.0) nz = 64.0;
    {
        double px = zcx + (mx - rVid.w / 2.0) / (kx * zoom);
        double py = zcy + (my - rVid.h / 2.0) / (ky * zoom);
        zcx = px - (mx - rVid.w / 2.0) / (kx * nz);
        zcy = py - (my - rVid.h / 2.0) / (ky * nz);
    }
    zoom = nz;
    if (zoom <= 1.0001 && zoom >= 0.9999) { zoom = 1.0; zcx = fw / 2.0; zcy = fh / 2.0; }
    dirty = 1;
}

static void zoom_reset(void)
{
    zoom = 1.0;
    if (cur) { zcx = cur->width / 2.0; zcy = cur->height / 2.0; }
    dirty = 1;
}

static void reseek_here(void)
{
    request_seek(get_clock(), 0);
}

static void apply_speed(int idx)
{
    if (idx < 0) idx = 0;
    if (idx > 108) idx = 108;
    sp_idx = idx;
    speed = speeds[idx] / 100.0;
    reseek_here();
}

static void set_volume(int v)
{
    if (v < 0) v = 0;
    if (v > 200) v = 200;
    vol_pct = v;
    gain_dirty = 1;
    dirty = 1;
}

static void toggle_fullscreen(void)
{
    if (!fullscreen) {
        MONITORINFO mi;
        mi.cbSize = sizeof(mi);
        wp_prev.length = sizeof(wp_prev);
        GetWindowPlacement(hwnd, &wp_prev);
        style_prev = GetWindowLong(hwnd, GWL_STYLE);
        GetMonitorInfo(MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY), &mi);
        SetWindowLong(hwnd, GWL_STYLE, style_prev & ~WS_OVERLAPPEDWINDOW);
        SetWindowPos(hwnd, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top,
                     mi.rcMonitor.right - mi.rcMonitor.left,
                     mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        fullscreen = 1;
    } else {
        SetWindowLong(hwnd, GWL_STYLE, style_prev);
        SetWindowPlacement(hwnd, &wp_prev);
        SetWindowPos(hwnd, NULL, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        fullscreen = 0;
    }
}

static void do_play_toggle(void)
{
    if (!media_open) return;
    if (eof_flag && vq_cnt == 0 && paused) {
        request_seek(0, 0);
        set_paused(0);
        return;
    }
    set_paused(!paused);
}

static void do_action(int a)
{
    switch (a) {
    case 0: request_seek(get_clock() - 30, 0); break;
    case 1: request_seek(get_clock() - 5, 0); break;
    case 2: do_play_toggle(); break;
    case 3: request_seek(get_clock() + 5, 0); break;
    case 4: request_seek(get_clock() + 30, 0); break;
    case 5: set_volume(vol_pct - 10); break;
    case 6: set_volume(vol_pct + 10); break;
    case 7: muted = !muted; gain_dirty = 1; dirty = 1; break;
    case 8: zoom_mode = (zoom_mode == 1) ? 0 : 1; dirty = 1; break;
    case 9: zoom_mode = (zoom_mode == 2) ? 0 : 2; dirty = 1; break;
    case 10: fit_mode = (fit_mode + 1) % 3; zoom_reset(); break;
    case 11:
        rot = (rot + 90) % 360;
        zoom_reset();
        reseek_here();
        break;
    case 12: toggle_fullscreen(); break;
    case 13:
        nr_level = (nr_level + 1) % 7;
        reseek_here();
        break;
    case 14: repeat_mode = (repeat_mode + 1) % 3; dirty = 1; break;
    case 15: as_vis = !as_vis; dirty = 1; break;
    }
}

static double pct_from_x(const R *r, int x)
{
    double p = (double)(x - r->x) / (double)r->w;
    if (p < 0) p = 0;
    if (p > 1) p = 1;
    return p;
}

static void adjust_av(int i)
{
    double v = (i == 4) ? 0.0 : av_off + as_step[i];
    if (v > 5.0) v = 5.0;
    if (v < -5.0) v = -5.0;
    if (fabs(v) < 0.0005) v = 0.0;
    av_off = v;
    dirty = 1;
}

static void on_lbutton_down(int x, int y)
{
    int i;
    if (!media_open) return;
    if (barvis) {
        R sz = rSeek; sz.y -= 6; sz.h += 12;
        if (in_r(&sz, x, y)) {
            drag = 1;
            drag_pct = pct_from_x(&rSeek, x);
            drag_fast = 1;
            last_seek_tick = 0;
            SetCapture(hwnd);
            dirty = 1;
            return;
        }
        for (i = 0; i < NBTN; i++)
            if (in_r(&rBtn[i], x, y)) { do_action(i); return; }
        if (as_vis)
            for (i = 0; i < 5; i++)
                if (in_r(&rAs[i], x, y)) { adjust_av(i); return; }
        for (i = 0; i < 3; i++)
            if (in_r(&rSp[i], x, y)) {
                if (i == 0) apply_speed(sp_idx - 1);
                else if (i == 1) apply_speed(sp_idx + 1);
                else apply_speed(99);
                return;
            }
        {
            R s2 = rSpS; s2.x -= 6; s2.w += 12;
            if (in_r(&s2, x, y)) {
                drag = 2;
                SetCapture(hwnd);
                sp_pending = (int)floor(pct_from_x(&rSpS, x) * 108.0 + 0.5);
                sp_idx = sp_pending;
                dirty = 1;
                return;
            }
            s2 = rNrS; s2.x -= 6; s2.w += 12;
            if (in_r(&s2, x, y)) {
                drag = 3;
                SetCapture(hwnd);
                nr_drag = (int)floor(pct_from_x(&rNrS, x) * 6.0 + 0.5);
                dirty = 1;
                return;
            }
        }
    }
    if (in_r(&rVid, x, y)) {
        if (zoom_mode == 1) zoom_at(x, y, 1.5);
        else if (zoom_mode == 2) zoom_at(x, y, 1.0 / 1.5);
        else do_play_toggle();      /* 拡大・縮小モードでなければ、クリックで再生/一時停止 */
    }
}

static void on_rbutton_down(int x, int y)
{
    if (!media_open || !in_r(&rVid, x, y)) return;
    if (zoom_mode == 1) zoom_at(x, y, 1.0 / 1.5);
    else if (zoom_mode == 2) zoom_at(x, y, 1.5);
}

static void on_mouse_move(int x, int y)
{
    (void)y;
    if (drag == 1) {
        drag_pct = pct_from_x(&rSeek, x);
        dirty = 1;
    } else if (drag == 2) {
        sp_pending = (int)floor(pct_from_x(&rSpS, x) * 108.0 + 0.5);
        sp_idx = sp_pending;
        dirty = 1;
    } else if (drag == 3) {
        nr_drag = (int)floor(pct_from_x(&rNrS, x) * 6.0 + 0.5);
        dirty = 1;
    }
}

static void on_lbutton_up(void)
{
    if (!drag) return;
    ReleaseCapture();
    if (drag == 1) {
        drag_fast = 0;
        request_seek(drag_pct * duration, 0);
    } else if (drag == 2) {
        apply_speed(sp_idx);
        sp_pending = -1;
    } else if (drag == 3) {
        if (nr_drag >= 0 && nr_drag != nr_level) {
            nr_level = nr_drag;
            reseek_here();
        }
        nr_drag = -1;
    }
    drag = 0;
    dirty = 1;
}

static void on_key(WPARAM k)
{
    int shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
    switch (k) {
    case VK_SPACE: do_play_toggle(); break;
    case VK_LEFT: request_seek(get_clock() - (shift ? 30 : 5), 0); break;
    case VK_RIGHT: request_seek(get_clock() + (shift ? 30 : 5), 0); break;
    case VK_UP: set_volume(vol_pct + 10); break;
    case VK_DOWN: set_volume(vol_pct - 10); break;
    case 'M': do_action(7); break;
    case 'F': case VK_F11: toggle_fullscreen(); break;
    case VK_ESCAPE: if (fullscreen) toggle_fullscreen(); break;
    case 'D': do_action(13); break;
    case 'H': barvis = !barvis; dirty = 1; break;
    case 'R': do_action(11); break;
    case 'Z': do_action(8); break;
    case 'X': do_action(9); break;
    case 'W': do_action(10); break;
    case VK_BACK: zoom_reset(); break;
    case VK_OEM_COMMA: adjust_av(shift ? 0 : 1); break;      /* , 音を早く */
    case VK_OEM_PERIOD: adjust_av(shift ? 3 : 2); break;     /* . 音を遅く */
    case VK_OEM_2: adjust_av(4); break;                      /* / リセット */
    case VK_OEM_4: apply_speed(sp_idx - 1); break;
    case VK_OEM_6: apply_speed(sp_idx + 1); break;
    case '0': apply_speed(99); break;
    case 'L': do_action(14); break;
    case 'Q': PostMessage(hwnd, WM_CLOSE, 0, 0); break;
    }
}

/* ------------------------------------------------------------------ リピート */
static int is_video_name(const WCHAR *n)
{
    const WCHAR *e = wcsrchr(n, L'.');
    if (!e) return 0;
    return !lstrcmpiW(e, L".mp4") || !lstrcmpiW(e, L".m4v") || !lstrcmpiW(e, L".mov") || !lstrcmpiW(e, L".3gp");
}

static int name_cmp(const void *a, const void *b)
{
    return lstrcmpiW((const WCHAR *)a, (const WCHAR *)b);
}

/* 同じフォルダの次の動画(名前順)。最後なら先頭へ戻る。見つからなければ0 */
static int next_file(WCHAR *out, int outn)
{
    static WCHAR names[512][260];
    WCHAR dir[1024], pat[1100];
    WIN32_FIND_DATAW fd;
    HANDLE h;
    int n = 0, i, idx = -1;
    WCHAR *sl;

    wcsncpy(dir, cur_path, 1023);
    dir[1023] = 0;
    sl = wcsrchr(dir, L'\\');
    if (!sl) return 0;
    sl[1] = 0;
    _snwprintf(pat, 1100, L"%ls*", dir);
    h = FindFirstFileW(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && is_video_name(fd.cFileName) && n < 512) {
            wcsncpy(names[n], fd.cFileName, 259);
            names[n][259] = 0;
            n++;
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    if (n == 0) return 0;
    qsort(names, n, sizeof(names[0]), name_cmp);
    {
        const WCHAR *base = wcsrchr(cur_path, L'\\');
        base = base ? base + 1 : cur_path;
        for (i = 0; i < n; i++)
            if (!lstrcmpiW(names[i], base)) { idx = i; break; }
    }
    idx = (idx + 1) % n;
    _snwprintf(out, outn, L"%ls%ls", dir, names[idx]);
    return 1;
}

static void on_ended(void)
{
    if (repeat_mode == 1) {
        request_seek(0, 0);
        return;
    }
    if (repeat_mode == 2) {
        WCHAR nx[1400];
        if (next_file(nx, 1400)) {
            if (!lstrcmpiW(nx, cur_path)) request_seek(0, 0);   /* 1本だけなら繰り返し */
            else open_media(nx);
            return;
        }
        request_seek(0, 0);
        return;
    }
    set_paused(1);
}

/* ------------------------------------------------------------------ 毎フレームの処理 */
static void tick(void)
{
    DWORD t = GetTickCount();
    AVFrame *taken = NULL;
    static int last_sec = -1;

    wave_pump();
    if (!media_open) {
        if (dirty) render();
        return;
    }
    /* ドラッグ中のシーク(キーフレームのみ・間引き) */
    if (drag == 1 && t - last_seek_tick > 100) {
        last_seek_tick = t;
        request_seek(drag_pct * duration, 1);
    }
    if (drag == 2 && sp_pending >= 0 && t - sp_last > 200 && sp_pending != -2) {
        int want = sp_pending;
        if (speeds[want] / 100.0 != speed) {
            sp_last = t;
            speed = speeds[want] / 100.0;
            reseek_here();
        }
    }
    /* 次に表示するフレームを取り出す */
    if (req_seq == done_seq) {
        double clk = get_clock() - (a_in_use ? av_off : 0.0);
        EnterCriticalSection(&vcs);
        while (vq_cnt > 0) {
            VF *a = &vq[vq_head];
            if (show_first) {
                taken = a->f;
                vq_head = (vq_head + 1) % VQN;
                vq_cnt--;
                show_first = 0;
                break;
            }
            if (paused) break;
            if (a->pts <= clk + 0.004) {
                int nxt = (vq_head + 1) % VQN;
                if (vq_cnt > 1 && vq[nxt].pts <= clk) {
                    av_frame_free(&a->f);       /* 遅れたフレームは捨てる */
                    vq_head = nxt;
                    vq_cnt--;
                    continue;
                }
                taken = a->f;
                vq_head = nxt;
                vq_cnt--;
            }
            break;
        }
        LeaveCriticalSection(&vcs);
        if (taken) {
            int nw = taken->width, nh = taken->height;
            if (cur && (cur->width != nw || cur->height != nh)) {
                zcx = nw / 2.0; zcy = nh / 2.0; zoom = 1.0;
            } else if (!cur) {
                zcx = nw / 2.0; zcy = nh / 2.0;
            }
            if (cur) av_frame_free(&cur);
            cur = taken;
            dirty = 1;
        }
        /* 再生終了 */
        if (eof_flag && vq_cnt == 0 && !paused && !taken && (!a_first_set || wave_idle())) {
            on_ended();
        }
    }
    {
        int s = (int)get_clock();
        if (s != last_sec) { last_sec = s; dirty = 1; }
    }
    if (dirty) render();
}

/* ------------------------------------------------------------------ ウィンドウ */
static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_SIZE:
        W = LOWORD(l);
        H = HIWORD(l);
        dirty = 1;
        return 0;
    case WM_TIMER:
        tick();
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        BeginPaint(h, &ps);
        EndPaint(h, &ps);
        dirty = 1;
        render();
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_LBUTTONDOWN:
        on_lbutton_down((short)LOWORD(l), (short)HIWORD(l));
        return 0;
    case WM_RBUTTONDOWN:
        on_rbutton_down((short)LOWORD(l), (short)HIWORD(l));
        return 0;
    case WM_MOUSEMOVE:
        on_mouse_move((short)LOWORD(l), (short)HIWORD(l));
        return 0;
    case WM_LBUTTONUP:
        on_lbutton_up();
        return 0;
    case WM_MOUSEWHEEL:
        set_volume(vol_pct + ((short)HIWORD(w) > 0 ? 10 : -10));
        return 0;
    case WM_KEYDOWN:
        on_key(w);
        return 0;
    case WM_COPYDATA: {
        COPYDATASTRUCT *cd = (COPYDATASTRUCT *)l;
        WCHAR p2[1024];
        if (cd && cd->lpData && cd->cbData >= 2 && cd->cbData < sizeof(p2)) {
            memcpy(p2, cd->lpData, cd->cbData);
            p2[cd->cbData / 2 - 1] = 0;
            open_media(p2);
            if (IsIconic(h)) ShowWindow(h, SW_RESTORE);
            SetForegroundWindow(h);
        }
        return TRUE;
    }
    case WM_DROPFILES: {
        WCHAR p[1024];
        if (DragQueryFileW((HDROP)w, 0, p, 1024)) open_media(p);
        DragFinish((HDROP)w);
        return 0;
    }
    case WM_DESTROY:
        close_media();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

int WINAPI wWinMain(HINSTANCE hi, HINSTANCE hp, LPWSTR cmd, int show)
{
    WNDCLASSW wc;
    MSG ms;
    int i, argc;
    LPWSTR *argv;
    (void)hp; (void)cmd;

    /* すでに起動していたら、そのウィンドウに開くファイルを渡して終了(1つのウィンドウで再生) */
    CreateMutexW(NULL, TRUE, L"BNTinyPlayerSingleInstance");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND ex = FindWindowW(L"BNTinyPlayer", NULL);
        LPWSTR *av = CommandLineToArgvW(GetCommandLineW(), &argc);
        if (ex) {
            if (av && argc >= 2) {
                COPYDATASTRUCT cd;
                cd.dwData = 1;
                cd.cbData = (DWORD)((wcslen(av[1]) + 1) * sizeof(WCHAR));
                cd.lpData = av[1];
                SendMessageW(ex, WM_COPYDATA, 0, (LPARAM)&cd);
            } else {
                if (IsIconic(ex)) ShowWindow(ex, SW_RESTORE);
                SetForegroundWindow(ex);
            }
        }
        if (av) LocalFree(av);
        return 0;
    }
    QueryPerformanceFrequency(&qpf);
    InitializeCriticalSection(&vcs);
    InitializeCriticalSection(&fcs);
    InitializeCriticalSection(&wcs);
    av_log_set_level(AV_LOG_QUIET);
    for (i = 0; i < 100; i++) speeds[i] = i + 1;
    for (i = 0; i < 9; i++) speeds[100 + i] = 200 + i * 100;
    timeBeginPeriod(1);

    memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc = wndproc;
    wc.hInstance = hi;
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.lpszClassName = L"BNTinyPlayer";
    wc.hIcon = LoadIcon(NULL, IDI_APPLICATION);
    RegisterClassW(&wc);
    hwnd = CreateWindowExW(WS_EX_ACCEPTFILES, L"BNTinyPlayer", L"BlockNoise Tiny Player",
                           WS_OVERLAPPEDWINDOW | WS_VISIBLE, CW_USEDEFAULT, CW_USEDEFAULT,
                           1024, 700, NULL, NULL, hi, NULL);
    DragAcceptFiles(hwnd, TRUE);
    font = CreateFontW(-13, 0, 0, 0, FW_NORMAL, 0, 0, 0, SHIFTJIS_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Meiryo UI");
    { RECT r; GetClientRect(hwnd, &r); W = r.right; H = r.bottom; }
    ShowWindow(hwnd, show);
    SetTimer(hwnd, 1, 8, NULL);

    argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv && argc >= 2) open_media(argv[1]);
    if (argv) LocalFree(argv);

    while (GetMessage(&ms, NULL, 0, 0) > 0) {
        TranslateMessage(&ms);
        DispatchMessage(&ms);
    }
    timeEndPeriod(1);
    return 0;
}
