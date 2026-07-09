/**
 * K230 JPEG Streamer v4 - Hybrid: correct API order + working VB pool sizes
 * GC2093 + hardware VENC JPEG, outputs /sharefs/frame.jpg
 *
 * Fixes:
 *   v3→v4: Match old working VB pool sizes (v3's 40MB pools exceeded memory)
 *          Pre-allocate pack buffer like official sample_venc
 *          Add NULL checks before accessing stream data
 *   v2→v3: Correct API order, crop_win fix
 */

#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <signal.h>
#include <pthread.h>
#include <atomic>

#include "k_module.h"
#include "k_type.h"
#include "k_vb_comm.h"
#include "k_video_comm.h"
#include "k_sys_comm.h"
#include "mpi_vb_api.h"
#include "mpi_vicap_api.h"
#include "mpi_isp_api.h"
#include "mpi_sys_api.h"
#include "mpi_venc_api.h"

std::atomic<bool> app_run(true);

void fun_sig(int sig) { if (sig == SIGINT) app_run = false; }

/* ============ Config ============ */
#define ENC_WIDTH      640
#define ENC_HEIGHT     360
#define JPEG_QUALITY   50   /* 1-99, higher=better quality */
#define MAX_PACK_CNT   10

/* Align helpers */
#define VI_ALIGN_UP(addr, size)  (((addr) + ((size) - 1U)) & (~((size) - 1U)))

/*
 * VB pool sizes: use working sizes from old jpg_stream.cc (v2).
 * The official sample_venc uses 1920x1080-based sizes (~40MB total)
 * which may fail on RT-Smart's limited VB heap.
 * Old working sizes are sized for 640x360 output (~9MB total).
 */
#define FRAME_SZ   ((ENC_WIDTH * ENC_HEIGHT * 2 + 0xfff) & ~0xfff)      /* ~462848 */
#define STREAM_SZ  ((ENC_WIDTH * ENC_HEIGHT + 0xfff) & ~0xfff)           /* ~233472 */
#define INPUT_BLK_CNT   10
#define OUTPUT_BLK_CNT  20

/* ============ VB Init (old working sizes) ============ */
static int sample_vb_init(void)
{
    k_vb_config config;
    memset(&config, 0, sizeof(config));
    config.max_pool_cnt = 2;
    /* Pool 0: input YUV frames from VICAP */
    config.comm_pool[0].blk_cnt = INPUT_BLK_CNT;
    config.comm_pool[0].blk_size = FRAME_SZ;
    config.comm_pool[0].mode = VB_REMAP_MODE_NOCACHE;
    /* Pool 1: encoded JPEG stream from VENC */
    config.comm_pool[1].blk_cnt = OUTPUT_BLK_CNT;
    config.comm_pool[1].blk_size = STREAM_SZ;
    config.comm_pool[1].mode = VB_REMAP_MODE_NOCACHE;

    kd_mpi_vb_set_config(&config);

    k_vb_supplement_config sup;
    memset(&sup, 0, sizeof(sup));
    sup.supplement_config |= VB_SUPPLEMENT_JPEG_MASK;
    kd_mpi_vb_set_supplement_config(&sup);

    return kd_mpi_vb_init();
}

/* ============ VICAP Config (does NOT start stream!) ============ */
static int sample_vicap_config(k_u32 width, k_u32 height, k_vicap_sensor_type sensor_type)
{
    k_vicap_dev vicap_dev = VICAP_DEV_ID_0;
    k_vicap_chn vicap_chn = VICAP_CHN_ID_0;
    k_vicap_dev_attr dev_attr;
    k_vicap_chn_attr chn_attr;
    k_vicap_sensor_info sensor_info;

    memset(&dev_attr, 0, sizeof(dev_attr));
    memset(&chn_attr, 0, sizeof(chn_attr));
    memset(&sensor_info, 0, sizeof(sensor_info));

    /* Get sensor info */
    sensor_info.sensor_type = sensor_type;
    kd_mpi_vicap_get_sensor_info(sensor_info.sensor_type, &sensor_info);

    /* Device attr - use sensor native resolution */
    dev_attr.acq_win.width = sensor_info.width;
    dev_attr.acq_win.height = sensor_info.height;
    dev_attr.mode = VICAP_WORK_ONLINE_MODE;
    dev_attr.pipe_ctrl.data = 0xFFFFFFFF;
    dev_attr.pipe_ctrl.bits.af_enable = 0;
    dev_attr.pipe_ctrl.bits.ahdr_enable = 0;
    dev_attr.pipe_ctrl.bits.dnr3_enable = 0;
    memcpy(&dev_attr.sensor_info, &sensor_info, sizeof(sensor_info));
    kd_mpi_vicap_set_dev_attr(vicap_dev, dev_attr);

    /* Channel attr - explicit crop from sensor, scale to output */
    width = VI_ALIGN_UP(width, 16);
    chn_attr.out_win.width = width;
    chn_attr.out_win.height = height;
    chn_attr.crop_win = dev_attr.acq_win;    /* crop from full sensor frame */
    chn_attr.scale_win = chn_attr.out_win;   /* scale down to output size */
    chn_attr.crop_enable = K_TRUE;
    chn_attr.scale_enable = K_TRUE;
    chn_attr.chn_enable = K_TRUE;
    chn_attr.alignment = 12;
    chn_attr.pix_format = PIXEL_FORMAT_YVU_PLANAR_420;   /* YVU planar - matches GC2093 ISP output */
    chn_attr.buffer_num = INPUT_BLK_CNT;
    chn_attr.buffer_size = (width * height * 3 / 2 + 0xfff) & ~0xfff;
    kd_mpi_vicap_set_chn_attr(vicap_dev, vicap_chn, chn_attr);

    kd_mpi_vicap_set_database_parse_mode(vicap_dev, VICAP_DATABASE_PARSE_XML_JSON);

    /* Init only - do NOT start stream here! */
    return kd_mpi_vicap_init(vicap_dev);
}

/* ============ VICAP Start (separate!) ============ */
static void sample_vicap_start(void)
{
    kd_mpi_vicap_start_stream(VICAP_DEV_ID_0);
}

/* ============ VICAP Stop ============ */
static void sample_vicap_stop(void)
{
    kd_mpi_vicap_stop_stream(VICAP_DEV_ID_0);
    kd_mpi_vicap_deinit(VICAP_DEV_ID_0);
}

/* ============ Bind VI → VENC ============ */
static void sample_vi_bind_venc(k_u32 chn_id)
{
    k_mpp_chn vi_mpp_chn;
    k_mpp_chn venc_mpp_chn;

    vi_mpp_chn.mod_id = K_ID_VI;
    vi_mpp_chn.dev_id = VICAP_DEV_ID_0;
    vi_mpp_chn.chn_id = VICAP_CHN_ID_0;

    venc_mpp_chn.mod_id = K_ID_VENC;
    venc_mpp_chn.dev_id = 0;
    venc_mpp_chn.chn_id = chn_id;

    kd_mpi_sys_bind(&vi_mpp_chn, &venc_mpp_chn);
}

/* ============ Unbind ============ */
static void sample_vi_unbind_venc(k_u32 chn_id)
{
    k_mpp_chn vi_mpp_chn;
    k_mpp_chn venc_mpp_chn;

    vi_mpp_chn.mod_id = K_ID_VI;
    vi_mpp_chn.dev_id = VICAP_DEV_ID_0;
    vi_mpp_chn.chn_id = VICAP_CHN_ID_0;

    venc_mpp_chn.mod_id = K_ID_VENC;
    venc_mpp_chn.dev_id = 0;
    venc_mpp_chn.chn_id = chn_id;

    kd_mpi_sys_unbind(&vi_mpp_chn, &venc_mpp_chn);
}

/* ============ Exit thread ============ */
static void *exit_thread(void *arg)
{
    (void)arg;
    printf("\n=== K230 JPEG Streamer v3 (official pattern) ===\n");
    printf("Output: /sharefs/frame.jpg  %dx%d  q=%d\n", ENC_WIDTH, ENC_HEIGHT, JPEG_QUALITY);
    printf("Press 'q' to exit\n\n");
    while (getchar() != 'q') usleep(10000);
    app_run = false;
    return NULL;
}

/* ============ Main ============ */
int main(int argc, char *argv[])
{
    (void)argc; (void)argv;

    signal(SIGINT, fun_sig);

    pthread_t exit_tid;
    pthread_create(&exit_tid, NULL, exit_thread, NULL);

    k_vicap_sensor_type sensor_type = GC2093_MIPI_CSI2_1920X1080_30FPS_10BIT_LINEAR;
    int venc_chn = 0;
    int width = ENC_WIDTH;
    int height = ENC_HEIGHT;

    /* === Step 1: Clean up any stale VB and re-init === */
    printf("[1/6] Init VB (pool0:%d*%d pool1:%d*%d)...\n",
           INPUT_BLK_CNT, FRAME_SZ, OUTPUT_BLK_CNT, STREAM_SZ);
    kd_mpi_vb_exit();
    usleep(100000);
    if (sample_vb_init()) {
        printf("VB init failed!\n");
        return -1;
    }

    /* === Step 2: Create + Start VENC (JPEG) === */
    printf("[2/6] Init VENC JPEG (%dx%d, q=%d)...\n", width, height, JPEG_QUALITY);
    k_venc_chn_attr attr;
    memset(&attr, 0, sizeof(attr));
    attr.venc_attr.pic_width = width;
    attr.venc_attr.pic_height = height;
    attr.venc_attr.stream_buf_size = STREAM_SZ;
    attr.venc_attr.stream_buf_cnt = OUTPUT_BLK_CNT;
    attr.venc_attr.type = K_PT_JPEG;
    attr.rc_attr.rc_mode = K_VENC_RC_MODE_MJPEG_FIXQP;
    attr.rc_attr.mjpeg_fixqp.src_frame_rate = 30;
    attr.rc_attr.mjpeg_fixqp.dst_frame_rate = 30;
    attr.rc_attr.mjpeg_fixqp.q_factor = JPEG_QUALITY;

    kd_mpi_venc_create_chn(venc_chn, &attr);
    kd_mpi_venc_start_chn(venc_chn);

    /* === Step 3: Config VICAP (config only, NO start!) === */
    printf("[3/6] Config VICAP (GC2093)...\n");
    sample_vicap_config(width, height, sensor_type);

    /* === Step 4: Bind VICAP → VENC === */
    printf("[4/6] Bind VICAP → VENC...\n");
    sample_vi_bind_venc(venc_chn);

    /* === Step 5: Start VICAP stream AFTER bind === */
    printf("[5/6] Start VICAP stream...\n");
    sample_vicap_start();

    /* === Step 6: Main loop - query status, alloc, get, write, free === */
    printf("[6/6] Streaming! Output: /sharefs/frame.jpg\n\n");

    int frame_count = 0;
    k_venc_stream stream;

    while (app_run) {
        /* Query how many packs are ready */
        k_venc_chn_status status;
        memset(&status, 0, sizeof(status));
        int ret = kd_mpi_venc_query_status(venc_chn, &status);
        if (ret != 0) {
            usleep(10000);
            continue;
        }

        k_u32 pack_cnt = (status.cur_packs > 0) ? status.cur_packs : 1;
        if (pack_cnt > MAX_PACK_CNT) pack_cnt = MAX_PACK_CNT;

        /* Pre-allocate pack buffer (official sample_venc pattern) */
        stream.pack_cnt = 0;
        stream.pack = (k_venc_pack *)malloc(sizeof(k_venc_pack) * pack_cnt);
        if (!stream.pack) {
            printf("malloc pack failed!\n");
            break;
        }
        memset(stream.pack, 0, sizeof(k_venc_pack) * pack_cnt);

        ret = kd_mpi_venc_get_stream(venc_chn, &stream, 33);  /* ~30fps */
        if (ret == 0 && stream.pack_cnt > 0 && stream.pack != NULL) {
            FILE *fp = fopen("/sharefs/frame.jpg", "wb");
            if (fp) {
                for (k_u32 i = 0; i < stream.pack_cnt && i < pack_cnt; i++) {
                    if (stream.pack[i].type != K_VENC_HEADER) {
                        void *p = kd_mpi_sys_mmap(stream.pack[i].phys_addr, stream.pack[i].len);
                        if (p) {
                            fwrite(p, 1, stream.pack[i].len, fp);
                            kd_mpi_sys_munmap(p, stream.pack[i].len);
                        }
                    }
                }
                fclose(fp);
            }
            frame_count++;
            if (frame_count <= 5) printf(".");
        }

        /* Release and free (must do after each get_stream) */
        kd_mpi_venc_release_stream(venc_chn, &stream);
        if (stream.pack) {
            free(stream.pack);
            stream.pack = NULL;
        }
    }

    /* === Cleanup (reverse order) === */
    printf("\nFrames encoded: %d\n", frame_count);
    printf("Cleaning up...\n");

    sample_vicap_stop();
    sample_vi_unbind_venc(venc_chn);
    kd_mpi_venc_stop_chn(venc_chn);
    kd_mpi_venc_destroy_chn(venc_chn);
    kd_mpi_vb_exit();

    pthread_join(exit_tid, NULL);
    printf("Done.\n");
    return 0;
}
