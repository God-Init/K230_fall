/**
 * stream_guard - K230 streaming only, stable VENC JPEG push
 * VICAP CHN0→VENC JPEG → /sharefs/frame.jpg
 * No AI - use falldown_detect separately for fall detection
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
void fun_sig(int sig) { if(sig == SIGINT) app_run = false; }

#define SENSOR_W  1920
#define SENSOR_H  1080
#define ENC_W     640
#define ENC_H     360
#define FRAME_SZ  ((ENC_W*ENC_H*2+0xfff)&~0xfff)
#define STREAM_SZ ((ENC_W*ENC_H+0xfff)&~0xfff)

/* ===== Main ===== */
int main(int argc, char *argv[]) {
    (void)argc; (void)argv;
    signal(SIGINT, fun_sig);

    /* 1. VB */
    printf("[1] VB init...\n");
    kd_mpi_vb_exit(); usleep(100000);
    k_vb_config vb; memset(&vb, 0, sizeof(vb));
    vb.max_pool_cnt = 2;
    vb.comm_pool[0].blk_cnt = 10; vb.comm_pool[0].blk_size = FRAME_SZ; vb.comm_pool[0].mode = VB_REMAP_MODE_NOCACHE;
    vb.comm_pool[1].blk_cnt = 15; vb.comm_pool[1].blk_size = STREAM_SZ; vb.comm_pool[1].mode = VB_REMAP_MODE_NOCACHE;
    k_vb_supplement_config sup; memset(&sup,0,sizeof(sup)); sup.supplement_config |= VB_SUPPLEMENT_JPEG_MASK;
    kd_mpi_vb_set_supplement_config(&sup); kd_mpi_vb_set_config(&vb); kd_mpi_vb_init();

    /* 2. VENC JPEG (CHN0 output) */
    printf("[2] VENC JPEG %dx%d...\n", ENC_W, ENC_H);
    k_venc_chn_attr va; memset(&va,0,sizeof(va));
    va.venc_attr.pic_width = ENC_W; va.venc_attr.pic_height = ENC_H;
    va.venc_attr.stream_buf_size = STREAM_SZ; va.venc_attr.stream_buf_cnt = 15;
    va.venc_attr.type = K_PT_JPEG; va.rc_attr.rc_mode = K_VENC_RC_MODE_MJPEG_FIXQP;
    va.rc_attr.mjpeg_fixqp.src_frame_rate = 30; va.rc_attr.mjpeg_fixqp.dst_frame_rate = 30;
    va.rc_attr.mjpeg_fixqp.q_factor = 45;
    kd_mpi_venc_create_chn(0, &va); kd_mpi_venc_start_chn(0);

    /* 3. VICAP (GC2093, CHN0→VENC, CHN1→AI) */
    printf("[3] VICAP GC2093...\n");
    k_vicap_dev dev = VICAP_DEV_ID_1;
    k_vicap_sensor_info si; memset(&si,0,sizeof(si));
    kd_mpi_vicap_get_sensor_info(GC2093_MIPI_CSI2_1920X1080_30FPS_10BIT_LINEAR, &si);
    k_vicap_dev_attr da; memset(&da,0,sizeof(da));
    da.acq_win.width = SENSOR_W; da.acq_win.height = SENSOR_H;
    da.mode = VICAP_WORK_ONLINE_MODE; da.pipe_ctrl.data = 0xFFFFFFFF;
    da.pipe_ctrl.bits.af_enable = 0; da.pipe_ctrl.bits.ahdr_enable = 0; da.pipe_ctrl.bits.dnr3_enable = 0;
    memcpy(&da.sensor_info, &si, sizeof(si));
    kd_mpi_vicap_set_dev_attr(dev, da);

    k_vicap_chn_attr ca; memset(&ca,0,sizeof(ca));
    ca.out_win.width = ENC_W; ca.out_win.height = ENC_H;
    ca.crop_win = da.acq_win; ca.scale_win = ca.out_win;
    ca.crop_enable = K_TRUE; ca.scale_enable = K_TRUE;
    ca.pix_format = PIXEL_FORMAT_YVU_PLANAR_420; ca.buffer_num = 10;
    ca.chn_enable = K_TRUE; ca.alignment = 12;
    ca.buffer_size = (ENC_W*ENC_H*3/2+0xfff)&~0xfff;
    kd_mpi_vicap_set_chn_attr(dev, VICAP_CHN_ID_0, ca);

    kd_mpi_vicap_set_database_parse_mode(dev, VICAP_DATABASE_PARSE_XML_JSON);
    kd_mpi_vicap_init(dev);

    /* 4. Bind CHN0→VENC */
    k_mpp_chn vic0 = {K_ID_VI, dev, VICAP_CHN_ID_0};
    k_mpp_chn ven0 = {K_ID_VENC, 0, 0};
    kd_mpi_sys_bind(&vic0, &ven0);
    kd_mpi_vicap_start_stream(dev);

    /* 5. Main loop: VENC→JPEG */
    printf("[4] Running: streaming...\n");
    k_venc_stream st;
    int fc = 0;

    while (app_run) {
        // VENC: query status, alloc pack, get stream, write file
        k_venc_chn_status status; memset(&status,0,sizeof(status));
        if (kd_mpi_venc_query_status(0, &status) == 0 && status.cur_packs > 0) {
            k_u32 pcnt = status.cur_packs; if (pcnt > 10) pcnt = 10;
            st.pack_cnt = 0;
            st.pack = (k_venc_pack*)malloc(sizeof(k_venc_pack) * pcnt);
            if (st.pack) {
                memset(st.pack, 0, sizeof(k_venc_pack) * pcnt);
                if (kd_mpi_venc_get_stream(0, &st, 100) == 0 && st.pack_cnt > 0) {
                    FILE *fp = fopen("frame.jpg", "wb");
                    if (fp) {
                        for (k_u32 i = 0; i < st.pack_cnt && i < pcnt; i++)
                            if (st.pack[i].type != K_VENC_HEADER) {
                                void *p = kd_mpi_sys_mmap(st.pack[i].phys_addr, st.pack[i].len);
                                if (p) { fwrite(p,1,st.pack[i].len,fp); kd_mpi_sys_munmap(p,st.pack[i].len); }
                            }
                        fclose(fp);
                    }
                    fc++;
                }
                kd_mpi_venc_release_stream(0, &st);
                free(st.pack); st.pack = NULL;
            }
        }

        if (fc % 150 == 0) printf("[sg] frames=%d\n", fc);
    }

    printf("\nDone: %d frames\n", fc);
    kd_mpi_vicap_stop_stream(dev); kd_mpi_vicap_deinit(dev);
    kd_mpi_venc_stop_chn(0); kd_mpi_venc_destroy_chn(0);
    kd_mpi_vb_exit();
    return 0;
}
