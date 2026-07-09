/**
 * K230 Fall Guard - Auto-start fall detection with LCD display
 *
 * Features:
 *   - VICAP CHN0 → VO (LCD 540x960) - live preview
 *   - VICAP CHN1 → BGR dump → KPU inference (224x224 MobileNetV2)
 *   - Fall detected → draw alert on LCD + write /sharefs/fall_alert.txt
 *   - Watches /sharefs/stop_guard to exit (for mode switch to streaming)
 *
 * Model: mobilenetv2_fall_detection_v2.kmodel
 * Input: 224x224 RGB, ImageNet normalization
 * Output: [NoFall, Fall] softmax
 */

#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <signal.h>
#include <pthread.h>
#include <atomic>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <chrono>
#include <fstream>

/* MPP */
#include "k_module.h"
#include "k_type.h"
#include "k_vb_comm.h"
#include "k_video_comm.h"
#include "k_sys_comm.h"
#include "mpi_vb_api.h"
#include "mpi_vicap_api.h"
#include "mpi_isp_api.h"
#include "mpi_sys_api.h"
#include "k_vo_comm.h"
#include "mpi_vo_api.h"
#include "k_connector_comm.h"
#include "mpi_connector_api.h"

/* nncase */
#include <nncase/runtime/interpreter.h>
#include <nncase/runtime/runtime_op_utility.h>

using namespace nncase;
using namespace nncase::runtime;
using namespace nncase::runtime::detail;

/* ============ Config ============ */
#define VI_ALIGN_UP(addr, size)  (((addr)+((size)-1U))&(~((size)-1U)))

#define ISP_IN_W  1920
#define ISP_IN_H  1080

/* VICAP output: landscape 960x540 → VO rotates 90° → LCD portrait 540x960 */
#define VICAP_W   960   /* Must be 16-aligned */
#define VICAP_H   540
#define VO_W      540   /* After rotation */
#define VO_H      960

#define AI_W      1280
#define AI_H      720
#define MODEL_W   224
#define MODEL_H   224
#define MODEL_C   3

/* VB pools - use aligned width for ISP buffer calculation */
#define VP0_W     VI_ALIGN_UP(VICAP_W, 16)
#define VP0_H     VICAP_H
#define POOL0_BLK_CNT  6
#define POOL0_SIZE     VICAP_ALIGN_UP((VP0_W * VP0_H * 3 / 2), VICAP_ALIGN_1K)
#define POOL1_BLK_CNT  6
#define POOL1_SIZE     VICAP_ALIGN_UP((AI_H * AI_W * 3), VICAP_ALIGN_1K)

/* Threshold */
#define FALL_CONFIDENCE  0.7f  /* Higher threshold to reduce false positives */

std::atomic<bool> app_run(true);
static float g_last_conf = 0.0f;

void fun_sig(int sig) { if(sig == SIGINT) app_run = false; }

/* ============ VB Init ============ */
static int vb_init(void)
{
    k_vb_config config;
    memset(&config, 0, sizeof(config));
    config.max_pool_cnt = 64;
    config.comm_pool[0].blk_cnt = POOL0_BLK_CNT;
    config.comm_pool[0].mode = VB_REMAP_MODE_NOCACHE;
    config.comm_pool[0].blk_size = POOL0_SIZE;
    config.comm_pool[1].blk_cnt = POOL1_BLK_CNT;
    config.comm_pool[1].mode = VB_REMAP_MODE_NOCACHE;
    config.comm_pool[1].blk_size = POOL1_SIZE;
    kd_mpi_vb_set_config(&config);
    k_vb_supplement_config sup;
    memset(&sup, 0, sizeof(sup));
    sup.supplement_config |= VB_SUPPLEMENT_JPEG_MASK;
    kd_mpi_vb_set_supplement_config(&sup);
    return kd_mpi_vb_init();
}

/* ============ Display Init (NT35516, 540x960 portrait via rotation) ============ */
static int display_init(void)
{
    k_connector_type type = NT35516_MIPI_2LAN_540X960_30FPS;
    k_connector_info info;
    memset(&info, 0, sizeof(info));
    if (kd_mpi_get_connector_info(type, &info)) return -1;
    k_s32 fd = kd_mpi_connector_open(info.connector_name);
    if (fd < 0) return -1;
    kd_mpi_connector_power_set(fd, K_TRUE);
    kd_mpi_connector_init(fd, info);

    k_vo_video_layer_attr attr;
    memset(&attr, 0, sizeof(attr));
    /* VICAP outputs 960x540 landscape, VO rotates 90° to 540x960 portrait */
    attr.img_size.width = VO_W;   /* 540 */
    attr.img_size.height = VO_H;  /* 960 */
    attr.pixel_format = PIXEL_FORMAT_YVU_PLANAR_420;
    attr.stride = (VO_W / 8 - 1) + ((VO_H - 1) << 16);
    attr.func = K_ROTATION_90;
    kd_mpi_vo_set_video_layer_attr(K_VO_LAYER1, &attr);
    kd_mpi_vo_enable_video_layer(K_VO_LAYER1);
    return 0;
}

/* ============ VICAP Init (CHN0→VO, CHN1→AI) ============ */
static int vicap_init(void)
{
    k_vicap_dev dev = VICAP_DEV_ID_0;
    k_vicap_sensor_info si;
    memset(&si, 0, sizeof(si));
    kd_mpi_vicap_get_sensor_info(GC2093_MIPI_CSI2_1920X1080_30FPS_10BIT_LINEAR, &si);

    /* Device */
    k_vicap_dev_attr da;
    memset(&da, 0, sizeof(da));
    da.acq_win.width = ISP_IN_W;
    da.acq_win.height = ISP_IN_H;
    da.mode = VICAP_WORK_ONLINE_MODE;
    da.pipe_ctrl.data = 0xFFFFFFFF;
    da.pipe_ctrl.bits.af_enable = 0;
    da.pipe_ctrl.bits.ahdr_enable = 0;
    da.pipe_ctrl.bits.dnr3_enable = 0;
    memcpy(&da.sensor_info, &si, sizeof(si));
    kd_mpi_vicap_set_dev_attr(dev, da);

    /* CHN0: YUV420 → VO (LCD display). VICAP outputs 960x540 landscape */
    k_vicap_chn_attr ca;
    memset(&ca, 0, sizeof(ca));
    ca.out_win.width = VICAP_W;   /* 960 */
    ca.out_win.height = VICAP_H;  /* 540 */
    ca.crop_win = da.acq_win;
    ca.scale_win = ca.out_win;
    ca.crop_enable = K_TRUE;
    ca.scale_enable = K_TRUE;
    ca.pix_format = PIXEL_FORMAT_YVU_PLANAR_420;
    ca.buffer_num = POOL0_BLK_CNT;
    ca.chn_enable = K_TRUE;
    ca.alignment = 12;
    ca.buffer_size = POOL0_SIZE;
    kd_mpi_vicap_set_chn_attr(dev, VICAP_CHN_ID_0, ca);

    /* CHN1: BGR888 → AI inference */
    ca.out_win.width = AI_W;
    ca.out_win.height = AI_H;
    ca.pix_format = PIXEL_FORMAT_BGR_888_PLANAR;
    ca.buffer_num = POOL1_BLK_CNT;
    ca.buffer_size = POOL1_SIZE;
    kd_mpi_vicap_set_chn_attr(dev, VICAP_CHN_ID_1, ca);

    kd_mpi_vicap_set_database_parse_mode(dev, VICAP_DATABASE_PARSE_XML_JSON);
    kd_mpi_vicap_init(dev);

    /* Bind CHN0 → VO (unbind first in case boot demo already bound it) */
    k_mpp_chn vm = {K_ID_VI, dev, VICAP_CHN_ID_0};
    k_mpp_chn vc = {K_ID_VO, K_VO_DISPLAY_DEV_ID, K_VO_DISPLAY_CHN_ID1};
    kd_mpi_sys_unbind(&vm, &vc);  /* ignore error if not bound */
    usleep(50000);
    int bind_ret = kd_mpi_sys_bind(&vm, &vc);
    printf("[vicap] bind CHN0→VO ret=%d\n", bind_ret);

    kd_mpi_vicap_start_stream(dev);
    return 0;
}

/* ============ AI Inference ============ */
static interpreter *g_interp = nullptr;

static int model_init(const char *kmodel_path)
{
    g_interp = new interpreter();
    std::ifstream ifs(kmodel_path, std::ios::binary);
    if (!ifs.is_open()) { printf("ERROR: cannot open %s\n", kmodel_path); return -1; }
    g_interp->load_model(ifs).expect("load_model failed");

    auto input_shape = g_interp->input_shape(0);
    printf("[AI] Model loaded, input: %d,%d,%d,%d\n",
           (int)input_shape[0], (int)input_shape[1], (int)input_shape[2], (int)input_shape[3]);

    auto input_desc = g_interp->input_desc(0);
    auto input_tensor = host_runtime_tensor::create(
        input_desc.datatype, input_shape, hrt::pool_shared).expect("create input failed");
    g_interp->input_tensor(0, input_tensor).expect("set input failed");
    return 0;
}

/* Fast nearest-neighbor resize: BGR interleaved → RGB planar uint8 CHW (no normalization for quantized model) */
static void preprocess_bgr(const uint8_t *bgr, uint8_t *rgb_out,
                           int src_w, int src_h, int dst_w, int dst_h)
{
    /* bgr: interleaved B,G,R. Output: RGB uint8 CHW [R*H*W][G*H*W][B*H*W] */
    int H = dst_h, W = dst_w;
    for (int y = 0; y < H; y++) {
        int sy = y * src_h / H;
        int di_y = y * W;
        for (int x = 0; x < W; x++) {
            int off = (sy * src_w + (x * src_w / W)) * 3;
            int di = di_y + x;
            rgb_out[0*H*W + di] = bgr[off + 2]; /* R */
            rgb_out[1*H*W + di] = bgr[off + 1]; /* G */
            rgb_out[2*H*W + di] = bgr[off + 0]; /* B */
        }
    }
}

static int model_infer(const uint8_t *bgr_data)
{
    if (!g_interp) return -1;

    auto input_shape = g_interp->input_shape(0);
    int ch = (int)input_shape[1], h = (int)input_shape[2], w = (int)input_shape[3];
    int total = ch * h * w;

    /* Check input dtype */
    auto input_desc = g_interp->input_desc(0);
    bool is_uint8 = (input_desc.datatype == dt_uint8);

    auto input_tensor = g_interp->input_tensor(0).expect("get input failed");
    auto dst_map = input_tensor.impl()->to_host().unwrap()
                       ->buffer().as_host().unwrap()
                       .map(map_access_::map_write).unwrap();
    auto dst = dst_map.buffer();

    if (is_uint8) {
        /* Quantized model: raw uint8 values, no normalization */
        preprocess_bgr(bgr_data, reinterpret_cast<uint8_t *>(dst.data()), AI_W, AI_H, w, h);
    } else {
        /* Float model: normalize with ImageNet stats */
        float *dst_f = reinterpret_cast<float *>(dst.data());
        const float mean[3] = {0.485f, 0.456f, 0.406f};
        const float std[3]  = {0.229f, 0.224f, 0.225f};
        for (int y = 0; y < h; y++) {
            int sy = y * AI_H / h;
            for (int x = 0; x < w; x++) {
                int off = (sy * AI_W + (x * AI_W / w)) * 3;
                int di = y * w + x;
                dst_f[0*h*w + di] = ((float)bgr_data[off+2] / 255.0f - mean[0]) / std[0];
                dst_f[1*h*w + di] = ((float)bgr_data[off+1] / 255.0f - mean[1]) / std[1];
                dst_f[2*h*w + di] = ((float)bgr_data[off+0] / 255.0f - mean[2]) / std[2];
            }
        }
    }

    hrt::sync(input_tensor, sync_op_t::sync_write_back, true).expect("sync failed");

    /* Run */
    auto start = std::chrono::steady_clock::now();
    g_interp->run().expect("run failed");
    auto stop = std::chrono::steady_clock::now();
    double ms = std::chrono::duration<double, std::milli>(stop - start).count();

    /* Get output */
    auto out = g_interp->output_tensor(0).expect("get output failed");
    auto out_buf = out.impl()->to_host().unwrap()
                       ->buffer().as_host().unwrap()
                       .map(map_access_::map_read).unwrap().buffer();
    float *scores = reinterpret_cast<float *>(out_buf.data());
    auto out_shape = g_interp->output_shape(0);
    int out_size = 1;
    for (size_t i = 0; i < out_shape.size(); i++) out_size *= (int)out_shape[i];
    if (out_size < 2) out_size = 2;

    /* Softmax */
    float max_s = scores[0];
    for (int i = 1; i < out_size; i++) if (scores[i] > max_s) max_s = scores[i];
    float sum = 0;
    float soft[2];
    for (int i = 0; i < 2; i++) { soft[i] = expf(scores[i] - max_s); sum += soft[i]; }
    soft[0] /= sum; soft[1] /= sum;

    g_last_conf = soft[1];
    printf("[AI] %.1fms %s NoFall:%.2f Fall:%.2f\n",
           ms, is_uint8 ? "u8" : "f32", soft[0], soft[1]);
    return (soft[1] > FALL_CONFIDENCE) ? 1 : 0;
}

/* ============ OSD Alert on LCD ============ */
static void draw_alert(int is_fall)
{
    k_vo_draw_frame frame;
    memset(&frame, 0, sizeof(frame));
    frame.draw_en = is_fall ? 1 : 0;
    frame.frame_num = 100;
    /* Red banner at top of screen */
    frame.line_x_start = 10;
    frame.line_x_end = 530;
    frame.line_y_start = 10;
    frame.line_y_end = 80;
    kd_mpi_vo_draw_frame(&frame);

    /* Bottom status bar */
    frame.draw_en = 1;
    frame.frame_num = 200;
    frame.line_x_start = 0;
    frame.line_x_end = 540;
    frame.line_y_start = 480;
    frame.line_y_end = 500;
    kd_mpi_vo_draw_frame(&frame);
}

/* ============ Write alert to sharefs (Linux side reads) ============ */
static void write_alert(float confidence)
{
    FILE *fp = fopen("/sharefs/fall_alert.txt", "w");
    if (fp) {
        fprintf(fp, "{\"type\":\"fall\",\"confidence\":%.2f,\"time\":%ld}\n",
                confidence, (long)time(NULL));
        fclose(fp);
    }
    /* Also save alert JPEG if streaming is running */
    system("cp /sharefs/frame.jpg /sharefs/fall_alert.jpg 2>/dev/null");
}

/* ============ Check for stop command ============ */
static bool should_stop(void)
{
    struct stat st;
    return (stat("/sharefs/stop_guard", &st) == 0);
}

/* ============ Exit thread ============ */
static void *exit_thread(void *arg)
{
    (void)arg;
    printf("\n=== K230 Fall Guard ===\n");
    printf("LCD: %dx%d (VICAP %dx%d) | AI: %dx%d→%dx%d\n",
           VO_W, VO_H, VICAP_W, VICAP_H, AI_W, AI_H, MODEL_W, MODEL_H);
    printf("Press 'q' to exit\n\n");
    while(getchar() != 'q') usleep(10000);
    app_run = false;
    return NULL;
}

/* ============ Main ============ */
int main(int argc, char *argv[])
{
    (void)argc; (void)argv;
    signal(SIGINT, fun_sig);

    pthread_t tid;
    pthread_create(&tid, NULL, exit_thread, NULL);

    /* 1. Init VB + Display + Camera */
    printf("[1/3] Init VB + Display + VICAP...\n");
    vb_init();
    display_init();
    vicap_init();

    /* 2. Load AI model */
    printf("[2/3] Load fall detection model...\n");
    const char *kmodel = "/sharefs/fall_detect/mobilenetv2_fall_detection_v2.kmodel";
    if (argc > 1) kmodel = argv[1];
    if (model_init(kmodel) < 0) {
        printf("Model load failed! Continuing without AI...\n");
    }

    /* 3. Main loop: dump BGR frame → AI every ~200ms */
    printf("[3/3] Running! LCD + AI fall detection\n\n");

    k_video_frame_info dump_info;
    int frame_count = 0, fall_count = 0;

    while (app_run && !should_stop()) {
        memset(&dump_info, 0, sizeof(dump_info));
        int ret = kd_mpi_vicap_dump_frame(VICAP_DEV_ID_0, VICAP_CHN_ID_1,
                                          VICAP_DUMP_RGB, &dump_info, 2000);
        if (ret == 0) {
            if (g_interp) {
                size_t bgr_size = AI_W * AI_H * 3;
                void *vbuf = kd_mpi_sys_mmap(dump_info.v_frame.phys_addr[0], bgr_size);
                if (vbuf) {
                    int is_fall = model_infer((const uint8_t *)vbuf);
                    if (is_fall) {
                        fall_count++;
                        write_alert(g_last_conf);
                        printf("FALL! conf=%.2f total=%d\n", g_last_conf, fall_count);
                    }
                    draw_alert(is_fall);
                    if (frame_count == 0) {
                        uint8_t *raw = (uint8_t *)vbuf;
                        printf("[dbg] B=%02x G=%02x R=%02x\n", raw[0], raw[1], raw[2]);
                    }
                    kd_mpi_sys_munmap(vbuf, bgr_size);
                }
            }
            kd_mpi_vicap_dump_release(VICAP_DEV_ID_0, VICAP_CHN_ID_1, &dump_info);
        }

        frame_count++;
        if (frame_count % 30 == 0) {
            printf("[guard] frames=%d falls=%d\n", frame_count, fall_count);
        }
    }

    /* Cleanup */
    printf("\nExiting... frames=%d falls=%d\n", frame_count, fall_count);
    unlink("/sharefs/stop_guard");

    kd_mpi_vicap_stop_stream(VICAP_DEV_ID_0);
    kd_mpi_vicap_deinit(VICAP_DEV_ID_0);
    kd_mpi_vo_disable_video_layer(K_VO_LAYER1);
    kd_mpi_vb_exit();
    if (g_interp) { delete g_interp; g_interp = nullptr; }

    pthread_join(tid, NULL);
    printf("Guard stopped.\n");
    return 0;
}
