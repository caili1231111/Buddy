#include "../nvme.h"
#include "./ftl.h"

static void bb_init_ctrl_str(FemuCtrl *n)
{
    static int fsid_vbb = 0;
    const char *vbbssd_mn = "FEMU BlackBox-SSD Controller";
    const char *vbbssd_sn = "vSSD";

    nvme_set_ctrl_name(n, vbbssd_mn, vbbssd_sn, &fsid_vbb);
}

/* bb <=> black-box */
static void bb_init(FemuCtrl *n, Error **errp)
{
    struct ssd *ssd = n->ssd = g_malloc0(sizeof(struct ssd));

    bb_init_ctrl_str(n);

    ssd->dataplane_started_ptr = &n->dataplane_started;
    ssd->ssdname = (char *)n->devname;
    femu_debug("Starting FEMU in Blackbox-SSD mode ...\n");
    ssd_init(n);
}

static void bb_switch_buddy_mode(FemuCtrl *n, const char *mode_name,
                                 bool baseline_large, bool baseline_small,
                                 bool enable_plan, bool enable_plan_plus,
                                 bool enable_expansion_gc,
                                 bool enable_copyback)
{
    struct ssd *ssd = n->ssd;

    if (!ssd || !ssd->sp.enable_Buddy) {
        femu_log("%s,FEMU Buddy mode switch [%s] ignored: enable_buddy is off\n",
                 n->devname, mode_name);
        return;
    }

    if (enable_plan_plus &&
        (ssd->sp.plan_plus_reserved_large_pcent < 0 ||
         ssd->sp.plan_plus_reserved_large_pcent > 100)) {
        femu_log("%s,FEMU Buddy mode switch [%s] rejected: "
                 "plan_plus_reserved_large_pcent=%d is invalid\n",
                 n->devname, mode_name,
                 ssd->sp.plan_plus_reserved_large_pcent);
        return;
    }

    ssd->sp.baseline_large = baseline_large;
    ssd->sp.baseline_small = baseline_small;
    ssd->sp.enable_plan = enable_plan;
    ssd->sp.enable_plan_plus = enable_plan_plus;
    ssd->sp.enable_expansion_gc = enable_expansion_gc;
    ssd->sp.enbale_copyback = enable_copyback;

    n->bb_params.baseline_large = baseline_large;
    n->bb_params.baseline_small = baseline_small;
    n->bb_params.enable_plan = enable_plan;
    n->bb_params.enable_plan_plus = enable_plan_plus;
    n->bb_params.enable_expansion_gc = enable_expansion_gc;
    n->bb_params.enable_copyback = enable_copyback;

    ssd_reset_buddy_for_mode_switch(n);

    femu_log("%s,FEMU Buddy mode switched to [%s]: "
             "baseline_large=%d baseline_small=%d plan=%d plan_plus=%d "
             "expansion_gc=%d copyback=%d plan_plus_reserved_large_pcent=%d\n",
             n->devname, mode_name, baseline_large, baseline_small,
             enable_plan, enable_plan_plus, enable_expansion_gc,
             enable_copyback, ssd->sp.plan_plus_reserved_large_pcent);
}

static void bb_set_plan_plus_reserved(FemuCtrl *n, uint32_t reserved_pcent)
{
    struct ssd *ssd = n->ssd;

    if (!ssd || !ssd->sp.enable_Buddy) {
        femu_log("%s,FEMU PLAN+ reserved switch ignored: enable_buddy is off\n",
                 n->devname);
        return;
    }

    if (reserved_pcent > 100) {
        femu_log("%s,FEMU PLAN+ reserved switch rejected: %u is invalid\n",
                 n->devname, reserved_pcent);
        return;
    }

    ssd->sp.plan_plus_reserved_large_pcent = (int)reserved_pcent;
    n->bb_params.plan_plus_reserved_large_pcent = (int)reserved_pcent;

    if (ssd->sp.enable_plan_plus) {
        ssd_reset_buddy_for_mode_switch(n);
    }

    femu_log("%s,FEMU PLAN+ reserved large percent set to %u%s\n",
             n->devname, reserved_pcent,
             ssd->sp.enable_plan_plus ? " and Buddy state reset" : "");
}

static void bb_flip(FemuCtrl *n, NvmeCmd *cmd)
{
    struct ssd *ssd = n->ssd;
    uint32_t cdw10 = le32_to_cpu(cmd->cdw10);
    uint32_t cdw11 = le32_to_cpu(cmd->cdw11);

    switch (cdw10) {
    case FEMU_ENABLE_GC_DELAY:
        ssd->sp.enable_gc_delay = true;
        femu_log("%s,FEMU GC Delay Emulation [Enabled]!\n", n->devname);
        break;
    case FEMU_DISABLE_GC_DELAY:
        ssd->sp.enable_gc_delay = false;
        femu_log("%s,FEMU GC Delay Emulation [Disabled]!\n", n->devname);
        break;
    case FEMU_ENABLE_DELAY_EMU:
        ssd->sp.pg_rd_lat = 45000;
        ssd->sp.pg_wr_lat = 400000;
        ssd->sp.blk_er_lat = 1500000;
        ssd->sp.ch_xfer_lat = 5000;
        femu_log("%s,FEMU Delay Emulation [Enabled]!\n", n->devname);
        break;
    case FEMU_DISABLE_DELAY_EMU:
        ssd->sp.pg_rd_lat = 0;
        ssd->sp.pg_wr_lat = 0;
        ssd->sp.blk_er_lat = 0;
        ssd->sp.ch_xfer_lat = 0;
        femu_log("%s,FEMU Delay Emulation [Disabled]!\n", n->devname);
        break;
    case FEMU_RESET_ACCT:
        n->nr_tt_ios = 0;
        n->nr_tt_late_ios = 0;
        femu_log("%s,Reset tt_late_ios/tt_ios,%lu/%lu\n", n->devname,
                n->nr_tt_late_ios, n->nr_tt_ios);
        break;
    case FEMU_ENABLE_LOG:
        n->print_log = true;
        femu_log("%s,Log print [Enabled]!\n", n->devname);
        break;
    case FEMU_DISABLE_LOG:
        n->print_log = false;
        femu_log("%s,Log print [Disabled]!\n", n->devname);
        break;
    case FEMU_BUDDY_MODE_FULL:
        bb_switch_buddy_mode(n, "full-buddy",
                             false, false, false, false, false, false);
        break;
    case FEMU_BUDDY_MODE_FULL_EXPANSION:
        bb_switch_buddy_mode(n, "full-buddy-expansion",
                             false, false, false, false, true, false);
        break;
    case FEMU_BUDDY_MODE_BASELINE_LARGE:
        bb_switch_buddy_mode(n, "baseline-large",
                             true, false, false, false, false, false);
        break;
    case FEMU_BUDDY_MODE_BASELINE_SMALL:
        bb_switch_buddy_mode(n, "baseline-small",
                             false, true, false, false, false, false);
        break;
    case FEMU_BUDDY_MODE_PLAN:
        bb_switch_buddy_mode(n, "plan",
                             false, false, true, false, false, false);
        break;
    case FEMU_BUDDY_MODE_PLAN_PLUS:
        bb_switch_buddy_mode(n, "plan-plus",
                             false, false, false, true, false, false);
        break;
    case FEMU_BUDDY_MODE_COPYBACK:
        bb_switch_buddy_mode(n, "copyback",
                             false, false, false, false, false, true);
        break;
    case FEMU_SET_PLAN_PLUS_RESERVED:
        bb_set_plan_plus_reserved(n, cdw11);
        break;
    default:
        printf("FEMU:%s,Not implemented flip cmd (%u)\n", n->devname, cdw10);
    }
}

static uint16_t bb_nvme_rw(FemuCtrl *n, NvmeNamespace *ns, NvmeCmd *cmd,
                           NvmeRequest *req)
{
    return nvme_rw(n, ns, cmd, req);
}

static uint16_t bb_io_cmd(FemuCtrl *n, NvmeNamespace *ns, NvmeCmd *cmd,
                          NvmeRequest *req)
{
    switch (cmd->opcode) {
    case NVME_CMD_READ:
    case NVME_CMD_WRITE:
        return bb_nvme_rw(n, ns, cmd, req);
    default:
        return NVME_INVALID_OPCODE | NVME_DNR;
    }
}

static uint16_t bb_admin_cmd(FemuCtrl *n, NvmeCmd *cmd)
{
    switch (cmd->opcode) {
    case NVME_ADM_CMD_FEMU_FLIP:
        bb_flip(n, cmd);
        return NVME_SUCCESS;
    default:
        return NVME_INVALID_OPCODE | NVME_DNR;
    }
}

int nvme_register_bbssd(FemuCtrl *n)
{
    n->ext_ops = (FemuExtCtrlOps) {
        .state            = NULL,
        .init             = bb_init,
        .exit             = NULL,
        .rw_check_req     = NULL,
        .admin_cmd        = bb_admin_cmd,
        .io_cmd           = bb_io_cmd,
        .get_log          = NULL,
    };

    return 0;
}
