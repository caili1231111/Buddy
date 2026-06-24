#include "ftl.h"

//#define FEMU_DEBUG_FTL

static void *ftl_thread(void *arg);

/* FDP forward declarations */
static void mark_page_valid_fdp(struct ssd *ssd, struct ppa *ppa,
                                FemuReclaimUnit *ru);
static void mark_page_invalid_fdp(struct ssd *ssd, struct ppa *ppa);
static int do_gc_fdp_style(struct ssd *ssd, uint16_t rgid, uint16_t ruhid,
                           bool force);
static void ssd_init_fdp_params(struct ssdparams *spp, FemuCtrl *n);
static void femu_fdp_ssd_init_reclaim_group(FemuCtrl *n, struct ssd *ssd);
static void femu_fdp_ssd_init_ru_handles(FemuCtrl *n, struct ssd *ssd);
static void ssd_trim_fdp_style(FemuCtrl *n, NvmeRequest *req, uint64_t slba,
                               uint32_t nlb);
static void ssd_reset_maptbl(struct ssd *ssd);


// for Buddy
static void buddy_init_expansion_state(struct plane_mananger *pm);
static void buddy_reset_expansion_state(struct plane_mananger *pm);
static void buddy_update_exp_threshold(struct plane_mananger *pm);
static void buddy_try_enqueue_expansion_candidate(struct ssd *ssd,
                                                  struct ppa *ppa_for_gc,
                                                  struct line *victim);
static int do_idle_expansion_gc_for_Buddy(struct ssd *ssd);



/*
 * ftl_fdp_alloc_event - allocate an FDP event from the FTL layer
 * Used by GC to generate controller events.
 */
static NvmeFdpEvent *ftl_fdp_alloc_event(struct ssd *ssd,
                                          NvmeFdpEventBuffer *ebuf)
{
    NvmeFdpEvent *ret;
    bool is_full = ebuf->next == ebuf->start && ebuf->nelems;
    ret = &ebuf->events[ebuf->next++];
    if (unlikely(ebuf->next == NVME_FDP_MAX_EVENTS)) {
        ebuf->next = 0;
    }
    if (is_full) {
        ebuf->start = ebuf->next;
    } else {
        ebuf->nelems++;
    }

    memset(ret, 0, sizeof(NvmeFdpEvent));
    return ret;
}



static inline bool should_gc(struct ssd *ssd)
{
    return (ssd->lm.free_line_cnt <= ssd->sp.gc_thres_lines);
}

static inline bool should_gc_high(struct ssd *ssd)
{
    return (ssd->lm.free_line_cnt <= ssd->sp.gc_thres_lines_high);
}


static int buddy_free_units(struct line_mgmt *lm)
{
    return lm->free_small_line_cnt + lm->free_medium_line_cnt * 2 + lm->free_large_line_cnt * 4;
}

static inline bool should_gc_for_Buddy(struct ssd *ssd, struct ppa* ppa)
{

    for (int i = 0 ; i < ssd->sp.nchs; i++)
    {
        for (int j = 0 ; j < ssd->sp.luns_per_ch; j++)
        {
            struct line_mgmt *lm = &ssd->pm[i][j].lm;
            int free_units = buddy_free_units(lm);
            if (free_units <= ssd->sp.gc_thres_lines_for_Buddy)
            {
                ftl_log("BUDDY_GC_TRIGGER ch=%d lun=%d free_units=%d th=%d "
                        "freeL=%d freeM=%d freeS=%d victimL=%d victimM=%d victimS=%d "
                        "fullL=%d fullM=%d fullS=%d\n",
                        i, j, free_units, ssd->sp.gc_thres_lines_for_Buddy,
                        lm->free_large_line_cnt, lm->free_medium_line_cnt,
                        lm->free_small_line_cnt, lm->victim_large_line_cnt,
                        lm->victim_medium_line_cnt, lm->victim_small_line_cnt,
                        lm->full_large_line_cnt, lm->full_medium_line_cnt,
                        lm->full_small_line_cnt);
                ppa->g.ch = i;
                ppa->g.lun = j;
                return true;
            }
            else if (ssd->sp.enable_plan_plus) // trigger gc for plan+ when large superblocks are not enough
            {
               if (ssd->pm[i][j].lm.free_large_line_cnt<= ssd->pm[i][j].lm.tt_large_lines * ssd->sp.plan_plus_reserved_large_pcent / 100)
               {
                   ppa->g.ch = i;
                   ppa->g.lun = j;
                   return true;
               }
            }
        }
    }
    return false;
}


static bool should_plan_plus_compact(struct ssd *ssd, struct line_mgmt *lm)
{
    return ssd->sp.enable_plan_plus &&
           lm->free_large_line_cnt <=
           lm->tt_large_lines * ssd->sp.plan_plus_reserved_large_pcent / 100;
}


static inline bool should_gc_high_for_Buddy(struct ssd *ssd, struct ppa* ppa)
{
    for (int i = 0 ; i < ssd->sp.nchs; i++)
    {
        for (int j = 0 ; j < ssd->sp.luns_per_ch; j++)
        {
            if (buddy_free_units(&ssd->pm[i][j].lm) <= ssd->sp.gc_thres_lines_high_for_Buddy)
            {
                ppa->g.ch = i;
                ppa->g.lun = j;
                return true;
            }
            else if (ssd->sp.enable_plan_plus) // trigger gc for plan+ when large superblocks are not enough
            {
               if (should_plan_plus_compact(ssd, &ssd->pm[i][j].lm))
               {
                   ppa->g.ch = i;
                   ppa->g.lun = j;
                   return true;
               }
            }
        }
    }
    return false;
}


/* FDP GC decision: returns rg index if GC needed, -1 otherwise */
static inline int16_t should_gc_fdp_style(struct ssd *ssd)
{
    for (int i = 0; i < (int)ssd->nrg; i++) {
        if (ssd->rg[i].ru_mgmt->free_ru_cnt <=
            ssd->rg[i].ru_mgmt->gc_thres_rus) {
            return i;
        }
    }
    return -1;
}

static inline int should_gc_high_fdp_style(struct ssd *ssd)
{
    for (int i = 0; i < (int)ssd->nrg; i++) {
        if (ssd->rg[i].ru_mgmt->free_ru_cnt <=
            ssd->rg[i].ru_mgmt->gc_thres_rus_high) {
            return i;
        }
    }
    return -1;
}

static inline struct ppa get_maptbl_ent(struct ssd *ssd, uint64_t lpn)
{
    return ssd->maptbl[lpn];
}

static inline void set_maptbl_ent(struct ssd *ssd, uint64_t lpn, struct ppa *ppa)
{
    ftl_assert(lpn < ssd->sp.tt_pgs);
    ssd->maptbl[lpn] = *ppa;
}

static uint64_t ppa2pgidx(struct ssd *ssd, struct ppa *ppa)
{
    struct ssdparams *spp = &ssd->sp;
    uint64_t pgidx;

    pgidx = ppa->g.ch  * spp->pgs_per_ch  + \
            ppa->g.lun * spp->pgs_per_lun + \
            ppa->g.pl  * spp->pgs_per_pl  + \
            ppa->g.blk * spp->pgs_per_blk + \
            ppa->g.pg;

    ftl_assert(pgidx < spp->tt_pgs);

    return pgidx;
}

static inline int cb_slot(struct ssd *ssd, struct ppa *ppa)
{
    return ppa->g.sec >= ssd->sp.secs_per_pg / 2;
}

static inline uint64_t get_rmap_ent(struct ssd *ssd, struct ppa *ppa)
{
    uint64_t pgidx = ppa2pgidx(ssd, ppa);

    if (ssd->sp.enbale_copyback && cb_slot(ssd, ppa)) {
        return ssd->cb_rmap_hi[pgidx];
    }

    return ssd->rmap[pgidx];
}



/* set rmap[page_no(ppa)] -> lpn */
static inline void set_rmap_ent(struct ssd *ssd, uint64_t lpn, struct ppa *ppa)
{
    uint64_t pgidx = ppa2pgidx(ssd, ppa);

    if (ssd->sp.enbale_copyback && cb_slot(ssd, ppa)) {
        ssd->cb_rmap_hi[pgidx] = lpn;
        if (lpn == INVALID_LPN) {
            ssd->cb_valid_mask[pgidx] &= ~2;
        } else {
            ssd->cb_valid_mask[pgidx] |= 2;
        }
    } else {
        ssd->rmap[pgidx] = lpn;
        if (ssd->sp.enbale_copyback) {
            if (lpn == INVALID_LPN) {
                ssd->cb_valid_mask[pgidx] &= ~1;
            } else {
                ssd->cb_valid_mask[pgidx] |= 1;
            }
        }
    }
}

static inline int victim_line_cmp_pri(pqueue_pri_t next, pqueue_pri_t curr)
{
    return (next > curr);
}

static inline pqueue_pri_t victim_line_get_pri(void *a)
{
    return ((struct line *)a)->vpc;
}

static inline void victim_line_set_pri(void *a, pqueue_pri_t pri)
{
    ((struct line *)a)->vpc = pri;
}

static inline size_t victim_line_get_pos(void *a)
{
    return ((struct line *)a)->pos;
}

static inline void victim_line_set_pos(void *a, size_t pos)
{
    ((struct line *)a)->pos = pos;
}

/* FDP: victim RU priority queue callbacks (greedy by vpc) */
static inline int victim_ru_cmp_pri(pqueue_pri_t next, pqueue_pri_t curr)
{
    return (next > curr);
}

static inline pqueue_pri_t victim_ru_get_pri(void *a)
{
    return ((FemuReclaimUnit *)a)->vpc;
}

static inline void victim_ru_set_pri(void *a, pqueue_pri_t pri)
{
    ((FemuReclaimUnit *)a)->vpc = pri;
}

static inline size_t victim_ru_get_pos(void *a)
{
    return ((FemuReclaimUnit *)a)->pos;
}

static inline void victim_ru_set_pos(void *a, size_t pos)
{
    ((FemuReclaimUnit *)a)->pos = pos;
}

/* FDP: victim RU priority queue callbacks (cost-benefit by my_cb) */
static inline int victim_ru_cmp_pri_by_cb(pqueue_pri_t next, pqueue_pri_t curr)
{
    return (next > curr);
}

static inline pqueue_pri_t victim_ru_get_pri_by_cb(void *a)
{
    /* cast float to pqueue_pri_t for ordering */
    return (pqueue_pri_t)((FemuReclaimUnit *)a)->my_cb;
}

static inline void victim_ru_set_pri_by_cb(void *a, pqueue_pri_t pri)
{
    ((FemuReclaimUnit *)a)->my_cb = (float)pri;
}

static void ssd_init_lines(struct ssd *ssd) // a line is a superblock
{
    struct ssdparams *spp = &ssd->sp;
    struct line_mgmt *lm = &ssd->lm;
    struct line *line;

    lm->tt_lines = spp->blks_per_pl;
    ftl_assert(lm->tt_lines == spp->tt_lines);
    lm->lines = g_malloc0(sizeof(struct line) * lm->tt_lines);

    QTAILQ_INIT(&lm->free_line_list);
    lm->victim_line_pq = pqueue_init(spp->tt_lines, victim_line_cmp_pri,
            victim_line_get_pri, victim_line_set_pri,
            victim_line_get_pos, victim_line_set_pos);
    QTAILQ_INIT(&lm->full_line_list);
    lm->free_line_cnt = 0;
    for (int i = 0; i < lm->tt_lines; i++) {
        line = &lm->lines[i];
        line->id = i;
        line->ipc = 0;
        line->vpc = 0;
        line->pos = 0;
        /* initialize all the lines as free lines */
        QTAILQ_INSERT_TAIL(&lm->free_line_list, line, entry);
        lm->free_line_cnt++;
    }

    ftl_assert(lm->free_line_cnt == lm->tt_lines);
    lm->victim_line_cnt = 0;
    lm->full_line_cnt = 0;

}

static void ssd_init_write_pointer(struct ssd *ssd)
{
    struct write_pointer *wpp = &ssd->wp;
    struct line_mgmt *lm = &ssd->lm;
    struct line *curline = NULL;

    curline = QTAILQ_FIRST(&lm->free_line_list);
    QTAILQ_REMOVE(&lm->free_line_list, curline, entry);
    lm->free_line_cnt--;
    /* wpp->curline is always our next-to-write super-block */
    wpp->curline = curline;
    wpp->ch = 0;
    wpp->lun = 0;
    wpp->pg = 0;
    wpp->blk = 0;
    wpp->pl = 0;
}

static struct line* get_free_lines_for_Buddy(struct ssd *ssd, struct ppa ppa, int size)
{
    struct plane_mananger *pm = &ssd->pm[ppa.g.ch][ppa.g.lun];
    struct line_mgmt *lm = &(pm->lm);
    struct line *curline = NULL;
    if (size == ssd->sp.large_superblock_size)
    {
       curline = QTAILQ_FIRST(&lm->free_large_line_list);
       if (!curline)
       {
       // ftl_log("No large free lines left in [%s] !!!!\n", ssd->ssdname);
        return NULL;
       }
       QTAILQ_REMOVE(&lm->free_large_line_list, curline, entry);
       lm->free_large_line_cnt--;
       pm->VL_E++;
    }
    else if (size == ssd->sp.medium_superblock_size)
    {
        if (lm->free_medium_line_cnt > 0)
        {
            curline = QTAILQ_FIRST(&lm->free_medium_line_list);
            if (!curline)
            {
                ftl_err("Error! Fail to allocate medium superblock in [%s] !!!!\n", ssd->ssdname);
                return NULL;
            }
            QTAILQ_REMOVE(&lm->free_medium_line_list, curline, entry);
            lm->free_medium_line_cnt--;
        }
        else // split from large superblock pool
        {
            struct line *temp_large_line = NULL, *Buddy_line1 = NULL, *Buddy_line2 = NULL;
            temp_large_line = get_free_lines_for_Buddy(ssd,ppa,size * 2);
            if (!temp_large_line)
            {
                ftl_err("Error! Fail to allocate medium superblock (due to no large superblock) in [%s] !!!!\n", ssd->ssdname);
                return NULL;
            }
            /* split one large superblock into two medium superblocks */
            temp_large_line->buddy_state = Buddy_Line_Unused; // mark the large line as unused since it is split into two medium lines
            int medium_line_id = temp_large_line->id * 2; // the adjcent two medium lines can be merged into one large line, sharing the same offset
            Buddy_line1 = &lm->medium_lines[medium_line_id];
            Buddy_line2 = &lm->medium_lines[medium_line_id+1];
            Buddy_line1->buddy_state = Buddy_Line_Open;
            Buddy_line2->buddy_state = Buddy_Line_Free;
            QTAILQ_INSERT_TAIL(&lm->free_medium_line_list, Buddy_line2, entry);
            lm->free_medium_line_cnt++;
            curline = Buddy_line1;
            Buddy_line1 = NULL;
            Buddy_line2 = NULL;
        }
    } 
    else if (size == ssd->sp.small_superblock_size) 
    {
        if (lm->free_small_line_cnt > 0)
        {
            curline = QTAILQ_FIRST(&lm->free_small_line_list);
            if (!curline)
            {
                ftl_err("Error! Fail to allocate small superblock in [%s] !!!!\n", ssd->ssdname);
                return NULL;
            }
            QTAILQ_REMOVE(&lm->free_small_line_list, curline, entry);
            lm->free_small_line_cnt--;
        }
        else // split from medium superblock pool
        {
            struct line *temp_medium_line = NULL, *Buddy_line1 = NULL, *Buddy_line2 = NULL;
            temp_medium_line = get_free_lines_for_Buddy(ssd,ppa,size * 2);
            if (!temp_medium_line)
            {
                ftl_err("Error! Fail to allocate small superblock (due to no medium superblock) in [%s] !!!!\n", ssd->ssdname);
                return NULL;
            }
            /* split one medium superblock into two small superblocks */
            temp_medium_line->buddy_state = Buddy_Line_Unused; // mark the medium line as unused since it is split into two small lines
            int small_line_id = temp_medium_line->id * 2; 
            Buddy_line1 = &lm->small_lines[small_line_id];
            Buddy_line2 =  &lm->small_lines[small_line_id+1];
            Buddy_line1->buddy_state = Buddy_Line_Open;
            Buddy_line2->buddy_state = Buddy_Line_Free;
            QTAILQ_INSERT_TAIL(&lm->free_small_line_list, Buddy_line2, entry);
            lm->free_small_line_cnt++;
            curline = Buddy_line1;
            Buddy_line1 = NULL;
            Buddy_line2 = NULL;
        }
    }
    if (curline != NULL)
    {
        curline->buddy_state = Buddy_Line_Open;
        curline->pg = 0;
        curline->pl = curline->base_plane_id;
        int free_units = buddy_free_units(lm);
        uint64_t alloc_count;

        if (size == ssd->sp.large_superblock_size) {
            alloc_count = ++ssd->buddy_alloc_large_lines;
        } else if (size == ssd->sp.medium_superblock_size) {
            alloc_count = ++ssd->buddy_alloc_medium_lines;
        } else {
            alloc_count = ++ssd->buddy_alloc_small_lines;
        }

        if (alloc_count <= 16 || alloc_count % 64 == 0 ||
            free_units <= ssd->sp.gc_thres_lines_for_Buddy + 16) {
            ftl_log("BUDDY_ALLOC ch=%d lun=%d size=%d blk=%d free_units=%d th=%d "
                    "freeL=%d freeM=%d freeS=%d allocL=%"PRIu64" allocM=%"PRIu64" allocS=%"PRIu64" "
                    "user_pages=%"PRIu64" gc_pages=%"PRIu64"\n",
                    ppa.g.ch, ppa.g.lun, size, curline->blk, free_units,
                    ssd->sp.gc_thres_lines_for_Buddy, lm->free_large_line_cnt,
                    lm->free_medium_line_cnt, lm->free_small_line_cnt,
                    ssd->buddy_alloc_large_lines,
                    ssd->buddy_alloc_medium_lines,
                    ssd->buddy_alloc_small_lines,
                    ssd->buddy_user_write_pages,
                    ssd->buddy_gc_write_pages);
        }
    }
    return curline;
}
static void ssd_init_write_pointer_for_Buddy(struct ssd *ssd)
{
    //ssd->pm = g_malloc0(sizeof(struct plane_mananger *) * ssd->sp.nchs);   
    for (int i = 0; i < ssd->sp.nchs; i++) {
       // ssd->pm[i] = g_malloc0(sizeof(struct plane_mananger) * ssd->sp.luns_per_ch);
        for (int j = 0; j < ssd->sp.luns_per_ch; j++) {
            struct ppa ppa = (struct ppa){.g={.ch=i, .lun=j}};
            if (ssd->sp.baseline_small) {
                ssd->pm[i][j].wptr.small_superblock =
                    get_free_lines_for_Buddy(ssd, ppa, ssd->sp.small_superblock_size);
                if (!ssd->pm[i][j].wptr.small_superblock) {
                    ftl_err("Error! Fail to allocate small superblock for plane manager in [%s] !!!!\n", ssd->ssdname);
                    exit(1);
                }
            } 
            else if (ssd->sp.baseline_large || ssd->sp.enbale_copyback)
            {
                ssd->pm[i][j].wptr.large_superblock =
                    get_free_lines_for_Buddy(ssd, ppa, ssd->sp.large_superblock_size);
                if (!ssd->pm[i][j].wptr.large_superblock) {
                    ftl_err("Error! Fail to allocate large superblock for plane manager in [%s] !!!!\n", ssd->ssdname);
                    exit(1);
                }
               
            }
            else if (ssd->sp.enable_plan || ssd->sp.enable_plan_plus)
            {
                ssd->pm[i][j].wptr.large_superblock =
                    get_free_lines_for_Buddy(ssd, ppa, ssd->sp.large_superblock_size);
                if (!ssd->pm[i][j].wptr.large_superblock) {
                    ftl_err("Error! Fail to allocate large superblock for plane manager in [%s] !!!!\n", ssd->ssdname);
                    exit(1);
                }
                ssd->pm[i][j].wptr.small_superblock =
                    get_free_lines_for_Buddy(ssd, ppa, ssd->sp.small_superblock_size);
                  if (!ssd->pm[i][j].wptr.small_superblock) {
                    ftl_err("Error! Fail to allocate small superblock for plane manager in [%s] !!!!\n", ssd->ssdname);
                    exit(1);
                }
            }
            else 
            {
                  ssd->pm[i][j].wptr.large_superblock =
                    get_free_lines_for_Buddy(ssd, ppa, ssd->sp.large_superblock_size);
                    if (!ssd->pm[i][j].wptr.large_superblock)
                    {
                        ftl_err("Error! Fail to allocate large superblock for plane manager in [%s] !!!!\n", ssd->ssdname);
                        exit(1);
                    }
                    ssd->pm[i][j].wptr.medium_superblock =
                    get_free_lines_for_Buddy(ssd, ppa, ssd->sp.medium_superblock_size);
                    if (!ssd->pm[i][j].wptr.medium_superblock) {
                        ftl_err("Error! Fail to allocate medium superblock for plane manager in [%s] !!!!\n", ssd->ssdname);
                        exit(1);
                    }
                    ssd->pm[i][j].wptr.small_superblock =
                        get_free_lines_for_Buddy(ssd, ppa, ssd->sp.small_superblock_size);
                            if (!ssd->pm[i][j].wptr.small_superblock) {
                        ftl_err("Error! Fail to allocate small superblock for plane manager in [%s] !!!!\n", ssd->ssdname);
                        exit(1);
                    }      
            }
            ssd->pm[i][j].wptr.ch = i;
            ssd->pm[i][j].wptr.lun = j;
            struct line_mgmt *lm = &ssd->pm[i][j].lm;
            ftl_log("BUDDY_INIT ch=%d lun=%d free_units=%d th=%d high_th=%d "
                    "freeL=%d freeM=%d freeS=%d large_size=%d pages_per_line=%d\n",
                    i, j, buddy_free_units(lm),
                    ssd->sp.gc_thres_lines_for_Buddy,
                    ssd->sp.gc_thres_lines_high_for_Buddy,
                    lm->free_large_line_cnt, lm->free_medium_line_cnt,
                    lm->free_small_line_cnt, ssd->sp.large_superblock_size,
                    ssd->sp.large_superblock_size * ssd->sp.pgs_per_blk);
        }
    } 
}


static void ssd_init_lines_for_Buddy(struct ssd *ssd) 
{
   
    struct ssdparams *spp = &ssd->sp;
    struct line_mgmt *lm = NULL;
    struct line *line;
    ssd->pm = g_malloc0(sizeof(struct plane_mananger *) * ssd->sp.nchs);  
    for (int i = 0 ; i < spp->nchs; i++)
    {
        ssd->pm[i] = g_malloc0(sizeof(struct plane_mananger) * ssd->sp.luns_per_ch);
        for (int j = 0 ; j < spp->luns_per_ch; j++)
        {
           // ssd->pm[i][j].wptr.large_superblock = get_free_lines_for_Buddy(ssd, (struct ppa){.g={.ch=i, .lun=j}}, ssd->sp.large_superblock_size);
            lm = &ssd->pm[i][j].lm;
            buddy_init_expansion_state(&ssd->pm[i][j]);
            lm->tt_large_lines = spp->blks_per_pl;
            lm->tt_medium_lines = spp->blks_per_pl * 2;
            lm->tt_small_lines = spp->blks_per_pl * 4;
            // initialize large superblock lines
            lm->free_large_line_cnt = spp->blks_per_pl;
            lm->large_lines = g_malloc0(sizeof(struct line) * lm->tt_large_lines);
            QTAILQ_INIT(&lm->free_large_line_list);
            QTAILQ_INIT(&lm->full_large_line_list);
            lm->free_large_line_cnt = 0;
            for (int k = 0; k < lm->tt_large_lines; k++)  
            {
                line = &lm->large_lines[k];
                line->id = k;
                line->ipc = 0;
                line->vpc = 0;
                line->pos = 0;
                line->ch = i;
                line->lun = j;
                line->base_plane_id = 0;
                line->blk = k;
                line->pg = 0;
                line->line_size = ssd->sp.large_superblock_size;
                line->base_plane_id = 0;
                line->pl = line->base_plane_id;

                /* initialize all the lines as free large lines */
                QTAILQ_INSERT_TAIL(&lm->free_large_line_list, line, entry);
                lm->free_large_line_cnt++;
                line->buddy_state = Buddy_Line_Free;
            }
            ftl_assert(lm->free_large_line_cnt == lm->tt_large_lines);
            lm->victim_large_line_cnt = 0;
            lm->full_large_line_cnt = 0;
            //initialize medium superblock lines
            lm->medium_lines = g_malloc0(sizeof(struct line) * lm->tt_large_lines * 2);
            QTAILQ_INIT(&lm->free_medium_line_list);
            QTAILQ_INIT(&lm->full_medium_line_list);
            lm->free_medium_line_cnt = 0;
            for (int k = 0; k < lm->tt_large_lines * 2; k++) // the adjcent two medium lines can be merged into one large line, sharing the same offset
            {
                line = &lm->medium_lines[k];
                line->id = k;
                line->ipc = 0;
                line->vpc = 0;
                line->pos = 0; // all block are initilized as large superblock
                line->ch = i;
                line->lun = j;
                line->blk = k/2;
                line->pg = 0;
               // line->pl = line->base_plane_id;
                line->base_plane_id = k % 2 * ssd->sp.medium_superblock_size; // the adjcent two medium lines belong to different planes, so the base plane id is different
                line->pl = line->base_plane_id;
                line->line_size = ssd->sp.medium_superblock_size;
                line->buddy_state = Buddy_Line_Unused;// initialize buddy state for each line
            }
            lm->victim_medium_line_cnt = 0;
            lm->full_medium_line_cnt = 0;
         
            //initialize small superblock lines
            lm->small_lines = g_malloc0(sizeof(struct line) * lm->tt_large_lines * 4);
            QTAILQ_INIT(&lm->free_small_line_list);
            QTAILQ_INIT(&lm->full_small_line_list);
            lm->free_small_line_cnt = 0;
            for (int k = 0; k < lm->tt_large_lines * 4; k++) // the adjcent two small lines can be merged into one medium line, sharing the same offset
            {
                line = &lm->small_lines[k];
                line->id = k;
                line->ipc = 0;
                line->vpc = 0;
                line->pos = 0; // all block are initilized as large superblock
                line->ch = i;
                line->lun = j;
                line->blk = k/4;
                line->pg = 0;
                line->base_plane_id = k % 4 * ssd->sp.small_superblock_size; // the adjcent two medium lines belong to different planes, so the base plane id is different
                line->pl = line->base_plane_id;
                line->line_size = ssd->sp.small_superblock_size;
                line->buddy_state = Buddy_Line_Unused;

            }
            lm->victim_small_line_cnt = 0;
            lm->full_small_line_cnt = 0; 

            lm->victim_large_line_pq = pqueue_init(lm->tt_large_lines, victim_line_cmp_pri,
            victim_line_get_pri, victim_line_set_pri,
            victim_line_get_pos, victim_line_set_pos);

            lm->victim_medium_line_pq = pqueue_init(lm->tt_medium_lines, victim_line_cmp_pri,
            victim_line_get_pri, victim_line_set_pri,
            victim_line_get_pos, victim_line_set_pos);

            lm->victim_small_line_pq = pqueue_init(lm->tt_small_lines, victim_line_cmp_pri,
            victim_line_get_pri, victim_line_set_pri,
            victim_line_get_pos, victim_line_set_pos);
        }
    }


}




static inline void check_addr(int a, int max)
{
    ftl_assert(a >= 0 && a < max);
}

static struct line *get_next_free_line(struct ssd *ssd)
{
    struct line_mgmt *lm = &ssd->lm;
    struct line *curline = NULL;

    curline = QTAILQ_FIRST(&lm->free_line_list);
    if (!curline) {
        ftl_err("No free lines left in [%s] !!!!\n", ssd->ssdname);
        return NULL;
    }

    QTAILQ_REMOVE(&lm->free_line_list, curline, entry);
    lm->free_line_cnt--;
    return curline;
}

static void ssd_advance_write_pointer(struct ssd *ssd)
{
    struct ssdparams *spp = &ssd->sp;
    struct write_pointer *wpp = &ssd->wp;
    struct line_mgmt *lm = &ssd->lm;

    check_addr(wpp->ch, spp->nchs);
    wpp->ch++;
    if (wpp->ch == spp->nchs) {
        wpp->ch = 0;
        check_addr(wpp->lun, spp->luns_per_ch);
        wpp->lun++;
        /* in this case, we should go to next lun */
        if (wpp->lun == spp->luns_per_ch) {
            wpp->lun = 0;
            /* go to next page in the block */
            check_addr(wpp->pg, spp->pgs_per_blk);
            wpp->pg++;
            if (wpp->pg == spp->pgs_per_blk) {
                wpp->pg = 0;
                /* move current line to {victim,full} line list */
                if (wpp->curline->vpc == spp->pgs_per_line) {
                    /* all pgs are still valid, move to full line list */
                    ftl_assert(wpp->curline->ipc == 0);
                    QTAILQ_INSERT_TAIL(&lm->full_line_list, wpp->curline, entry);
                    lm->full_line_cnt++;
                } else {
                    ftl_assert(wpp->curline->vpc >= 0 && wpp->curline->vpc < spp->pgs_per_line);
                    /* there must be some invalid pages in this line */
                    ftl_assert(wpp->curline->ipc > 0);
                    pqueue_insert(lm->victim_line_pq, wpp->curline);
                    lm->victim_line_cnt++;
                }
                /* current line is used up, pick another empty line */
                check_addr(wpp->blk, spp->blks_per_pl);
                wpp->curline = NULL;
                wpp->curline = get_next_free_line(ssd);
                if (!wpp->curline) {
                    /* TODO */
                    abort();
                }
                wpp->blk = wpp->curline->id;
                check_addr(wpp->blk, spp->blks_per_pl);
                /* make sure we are starting from page 0 in the super block */
                ftl_assert(wpp->pg == 0);
                ftl_assert(wpp->lun == 0);
                ftl_assert(wpp->ch == 0);
                /* TODO: assume # of pl_per_lun is 1, fix later */
                ftl_assert(wpp->pl == 0);
            }
        }
    }
}



static void ssd_advance_write_pointer_for_Buddy(struct ssd *ssd, struct ppa ppa, int size)
{
    struct ssdparams *spp = &ssd->sp;
    check_addr(ppa.g.ch, spp->nchs);
    check_addr(ppa.g.lun, spp->luns_per_ch);
    struct write_pointer_for_Buddy *wpp = &ssd->pm[ppa.g.ch][ppa.g.lun].wptr;
    struct line_mgmt *lm = &ssd->pm[ppa.g.ch][ppa.g.lun].lm;
    struct line *current_line = NULL;

   // union line_list *temp_free_line_list;
    pqueue_t *temp_victim_line_pq;
    //QTAILQ_HEAD(victim_line_list, line) victim_line_list;
    union line_list *temp_full_line_list;


    if (size == ssd->sp.large_superblock_size)
    {
        current_line = wpp->large_superblock;
      ///  temp_free_line_list = &lm->free_large_line_list;
        temp_victim_line_pq = lm->victim_large_line_pq;
        temp_full_line_list = &lm->full_large_line_list;
    }
    else if (size == ssd->sp.medium_superblock_size)
    {
        current_line = wpp->medium_superblock;
      //  temp_free_line_list = &lm->free_medium_line_list;  
        temp_victim_line_pq = lm->victim_medium_line_pq;
        temp_full_line_list = &lm->full_medium_line_list;
    }
    else if (size == ssd->sp.small_superblock_size)
    {
        current_line = wpp->small_superblock;
     //   temp_free_line_list = &lm->free_small_line_list;
        temp_victim_line_pq = lm->victim_small_line_pq;
        temp_full_line_list = &lm->full_small_line_list;
    }

    ftl_assert(current_line->line_size == size);


    current_line->pl++;
    if (current_line->pl == current_line->base_plane_id + current_line->line_size) // current line is full
    {
        current_line->pl = current_line->base_plane_id;
        check_addr(current_line->pl, spp->pls_per_lun);
        check_addr(current_line->pg, spp->pgs_per_blk);
        current_line->pg++;
        if (current_line->pg == spp->pgs_per_blk) // current line is used up, move to {victim,full} line list
        {
            if(current_line->vpc == current_line->line_size * spp->pgs_per_blk)
            {
                /* all pgs are still valid, move to full line list */
                ftl_assert(current_line->ipc == 0);
                QTAILQ_INSERT_TAIL(temp_full_line_list, current_line, entry);
                current_line->buddy_state = Buddy_Line_Full;
                if (size == ssd->sp.large_superblock_size)
                {
                    lm->full_large_line_cnt++;
                    wpp->large_superblock = get_free_lines_for_Buddy(ssd, ppa, size);
                }
                else if (size == ssd->sp.medium_superblock_size)
                {
                    lm->full_medium_line_cnt++;
                    wpp->medium_superblock = get_free_lines_for_Buddy(ssd, ppa, size);
                }
                else if (size == ssd->sp.small_superblock_size)
                {
                    lm->full_small_line_cnt++;
                    wpp->small_superblock =  get_free_lines_for_Buddy(ssd, ppa, size);
                }
            } 
            else
            {
                ftl_assert(current_line->vpc >= 0 && current_line->vpc < current_line->line_size * spp->pgs_per_blk);
                /* there must be some invalid pages in this line */
                ftl_assert(current_line->ipc > 0);
                pqueue_insert(temp_victim_line_pq, current_line);
                current_line->buddy_state = Buddy_Line_Victim;
                if (size == ssd->sp.large_superblock_size)
                {
                    lm->victim_large_line_cnt++;
                    wpp->large_superblock = get_free_lines_for_Buddy(ssd, ppa, size);
                }
                else if (size == ssd->sp.medium_superblock_size)
                {
                    lm->victim_medium_line_cnt++;
                    wpp->medium_superblock = get_free_lines_for_Buddy(ssd, ppa, size);
                }
                else if (size == ssd->sp.small_superblock_size)
                {
                    lm->victim_small_line_cnt++;
                    wpp->small_superblock =  get_free_lines_for_Buddy(ssd, ppa, size);
                }
            }
        }
    }
}

static struct ppa get_new_page(struct ssd *ssd)
{
    struct write_pointer *wpp = &ssd->wp;
    struct ppa ppa;
    ppa.ppa = 0;
    ppa.g.ch = wpp->ch;
    ppa.g.lun = wpp->lun;
    ppa.g.pg = wpp->pg;
    ppa.g.blk = wpp->blk;
    ppa.g.pl = wpp->pl;
    ftl_assert(ppa.g.pl == 0);

    return ppa;
}

static inline bool buddy_can_fallback_to_smaller(struct ssd *ssd)
{
    return !ssd->sp.baseline_large &&
           !ssd->sp.baseline_small &&
           !ssd->sp.enable_plan &&
           !ssd->sp.enable_plan_plus &&
           !ssd->sp.enbale_copyback;
}

static inline void buddy_set_ppa_from_line(struct ppa *ppa, struct line *line)
{
    ppa->g.pl = line->pl;
    ppa->g.blk = line->blk;
    ppa->g.pg = line->pg;
    ppa->lineptr = line;
}

static struct ppa get_new_page_for_Buddy(struct ssd *ssd, uint64_t lpn, int size)
{
    //struct write_pointer *wpp = &ssd->wp;
    struct ppa ppa;
    ppa.ppa = 0;
    ppa.lineptr = NULL;
    ppa.g.ch = lpn % ssd->sp.nchs;
    ppa.g.lun = lpn / ssd->sp.nchs % ssd->sp.luns_per_ch;
    struct write_pointer_for_Buddy *wpp = &ssd->pm[ppa.g.ch][ppa.g.lun].wptr;
    if (size == ssd->sp.large_superblock_size)
    {
        if (wpp->large_superblock == NULL)
        {
            wpp->large_superblock = get_free_lines_for_Buddy(ssd, ppa, size);
        }
        if (wpp->large_superblock != NULL)
        {
            buddy_set_ppa_from_line(&ppa, wpp->large_superblock);
        }
        else if (buddy_can_fallback_to_smaller(ssd))
        {
            if (wpp->medium_superblock == NULL)
            {
                wpp->medium_superblock = get_free_lines_for_Buddy(ssd, ppa,
                    ssd->sp.medium_superblock_size);
            }
            if (wpp->medium_superblock != NULL) {
                ftl_log("BUDDY_FALLBACK ch=%d lun=%d lpn=%"PRIu64" "
                        "requested=large actual=medium\n",
                        ppa.g.ch, ppa.g.lun, lpn);
                buddy_set_ppa_from_line(&ppa, wpp->medium_superblock);
            } else {
                if (wpp->small_superblock == NULL)
                {
                    wpp->small_superblock = get_free_lines_for_Buddy(ssd, ppa,
                        ssd->sp.small_superblock_size);
                }
                if (wpp->small_superblock == NULL) {
                    ftl_err("BUDDY fallback failed: no large/medium/small "
                            "superblock ch=%d lun=%d lpn=%"PRIu64"\n",
                            ppa.g.ch, ppa.g.lun, lpn);
                    exit(1);
                }
                ftl_log("BUDDY_FALLBACK ch=%d lun=%d lpn=%"PRIu64" "
                        "requested=large actual=small\n",
                        ppa.g.ch, ppa.g.lun, lpn);
                buddy_set_ppa_from_line(&ppa, wpp->small_superblock);
            }
        }
        else if (ssd->sp.enable_plan || ssd->sp.enable_plan_plus)
        {
            if (wpp->small_superblock == NULL) // there are no free large superblocks, fallback to small superblock
            {
                wpp->small_superblock = get_free_lines_for_Buddy(ssd, ppa, ssd->sp.small_superblock_size);
            }
            if (wpp->small_superblock == NULL) {
                ftl_err("PLAN fallback failed: no small superblock ch=%d lun=%d lpn=%"PRIu64"\n",
                        ppa.g.ch, ppa.g.lun, lpn);
                exit(1);
            }
            buddy_set_ppa_from_line(&ppa, wpp->small_superblock);
        }
        else {
            ftl_err("No large superblock available ch=%d lun=%d lpn=%"PRIu64"\n",
                    ppa.g.ch, ppa.g.lun, lpn);
            exit(1);
        }
    }
    else if (size == ssd->sp.medium_superblock_size)
    {
        if (wpp->medium_superblock == NULL)
        {
            wpp->medium_superblock = get_free_lines_for_Buddy(ssd, ppa, size);
        }
        if (wpp->medium_superblock == NULL && buddy_can_fallback_to_smaller(ssd)) {
            if (wpp->small_superblock == NULL)
            { 
                wpp->small_superblock = get_free_lines_for_Buddy(ssd, ppa,
                    ssd->sp.small_superblock_size);
            }
            if (wpp->small_superblock != NULL) {
                ftl_log("BUDDY_FALLBACK ch=%d lun=%d lpn=%"PRIu64" "
                        "requested=medium actual=small\n",
                        ppa.g.ch, ppa.g.lun, lpn);
                buddy_set_ppa_from_line(&ppa, wpp->small_superblock);
            }
        }
        if (ppa.lineptr == NULL && wpp->medium_superblock == NULL) {
            ftl_err("No medium superblock available ch=%d lun=%d lpn=%"PRIu64"\n",
                    ppa.g.ch, ppa.g.lun, lpn);
            exit(1);
        }
        if (ppa.lineptr == NULL) {
            buddy_set_ppa_from_line(&ppa, wpp->medium_superblock);
        }
    }
    else
    {
        if (wpp->small_superblock == NULL)
        {
            wpp->small_superblock = get_free_lines_for_Buddy(ssd, ppa, size);
        }
        if (wpp->small_superblock == NULL) {
            ftl_err("No small superblock available ch=%d lun=%d lpn=%"PRIu64"\n",
                    ppa.g.ch, ppa.g.lun, lpn);
            exit(1);
        }
        buddy_set_ppa_from_line(&ppa, wpp->small_superblock);
    }
   // ftl_assert(ppa.g.pl == 0);
    return ppa;
}




static void check_params(struct ssdparams *spp)
{
    int exclusive_modes;

    /*
     * we are using a general write pointer increment method now, no need to
     * force luns_per_ch and nchs to be power of 2
     */

    //ftl_assert(is_power_of_2(spp->luns_per_ch));
    //ftl_assert(is_power_of_2(spp->nchs));

    if (!spp->enable_Buddy) {
        if (spp->baseline_large || spp->baseline_small ||
            spp->enable_plan || spp->enable_plan_plus ||
            spp->enable_expansion_gc || spp->enbale_copyback) {
            ftl_err("Buddy-specific knobs require enable_buddy=on "
                    "(baseline_large=%d baseline_small=%d plan=%d plan_plus=%d "
                    "expansion_gc=%d copyback=%d)\n",
                    spp->baseline_large, spp->baseline_small,
                    spp->enable_plan, spp->enable_plan_plus,
                    spp->enable_expansion_gc, spp->enbale_copyback);
            exit(1);
        }
        return;
    }

    if (spp->large_superblock_size <= 0 ||
        spp->medium_superblock_size <= 0 ||
        spp->small_superblock_size <= 0) {
        ftl_err("Invalid Buddy superblock sizes: large=%d medium=%d small=%d\n",
                spp->large_superblock_size, spp->medium_superblock_size,
                spp->small_superblock_size);
        exit(1);
    }

    if (spp->large_superblock_size % 4 != 0) {
        ftl_err("Invalid Buddy large superblock size %d: must be divisible by 4\n",
                spp->large_superblock_size);
        exit(1);
    }

    exclusive_modes = 0;
    exclusive_modes += spp->baseline_large ? 1 : 0;
    exclusive_modes += spp->baseline_small ? 1 : 0;
    exclusive_modes += spp->enable_plan ? 1 : 0;
    exclusive_modes += spp->enable_plan_plus ? 1 : 0;
    exclusive_modes += spp->enbale_copyback ? 1 : 0;

    if (exclusive_modes > 1) {
        ftl_err("Conflicting Buddy modes: choose at most one of "
                "baseline_large=%d baseline_small=%d plan=%d plan_plus=%d copyback=%d\n",
                spp->baseline_large, spp->baseline_small,
                spp->enable_plan, spp->enable_plan_plus, spp->enbale_copyback);
        exit(1);
    }

    if (spp->enable_expansion_gc && exclusive_modes > 0) {
        ftl_err("enable_expansion_gc is only valid with full Buddy mode; "
                "disable baseline/plan/plan_plus/copyback first\n");
        exit(1);
    }

    if (spp->enable_plan_plus &&
        (spp->plan_plus_reserved_large_pcent < 0 ||
         spp->plan_plus_reserved_large_pcent > 100)) {
        ftl_err("Invalid plan_plus_reserved_large_pcent=%d, expected 0..100\n",
                spp->plan_plus_reserved_large_pcent);
        exit(1);
    }
}

static void ssd_init_params(struct ssdparams *spp, FemuCtrl *n)
{
    spp->secsz = n->bb_params.secsz; // 512
    spp->secs_per_pg = n->bb_params.secs_per_pg; // 8
    spp->pgs_per_blk = n->bb_params.pgs_per_blk; //256
    spp->blks_per_pl = n->bb_params.blks_per_pl; /* 256 16GB */
    spp->pls_per_lun = n->bb_params.pls_per_lun; // 1
    spp->luns_per_ch = n->bb_params.luns_per_ch; // 8
    spp->nchs = n->bb_params.nchs; // 8

    spp->pg_rd_lat = n->bb_params.pg_rd_lat;
    spp->pg_wr_lat = n->bb_params.pg_wr_lat;
    spp->blk_er_lat = n->bb_params.blk_er_lat;
    spp->ch_xfer_lat = n->bb_params.ch_xfer_lat;
    spp->enable_Buddy = n->bb_params.enable_buddy;
    spp->enable_plan = n->bb_params.enable_plan;
    spp->enable_plan_plus = n->bb_params.enable_plan_plus;
    spp->plan_plus_reserved_large_pcent =
        n->bb_params.plan_plus_reserved_large_pcent;
    spp->enable_expansion_gc = n->bb_params.enable_expansion_gc;
    spp->baseline_large = n->bb_params.baseline_large;
    spp->baseline_small = n->bb_params.baseline_small;
    spp->enbale_copyback = n->bb_params.enable_copyback;

    /* calculated values */
    spp->secs_per_blk = spp->secs_per_pg * spp->pgs_per_blk;
    spp->secs_per_pl = spp->secs_per_blk * spp->blks_per_pl;
    spp->secs_per_lun = spp->secs_per_pl * spp->pls_per_lun;
    spp->secs_per_ch = spp->secs_per_lun * spp->luns_per_ch;
    spp->tt_secs = spp->secs_per_ch * spp->nchs;

    spp->pgs_per_pl = spp->pgs_per_blk * spp->blks_per_pl;
    spp->pgs_per_lun = spp->pgs_per_pl * spp->pls_per_lun;
    spp->pgs_per_ch = spp->pgs_per_lun * spp->luns_per_ch;
    spp->tt_pgs = spp->pgs_per_ch * spp->nchs;

    spp->blks_per_lun = spp->blks_per_pl * spp->pls_per_lun;
    spp->blks_per_ch = spp->blks_per_lun * spp->luns_per_ch;
    spp->tt_blks = spp->blks_per_ch * spp->nchs;

    spp->pls_per_ch =  spp->pls_per_lun * spp->luns_per_ch;
    spp->tt_pls = spp->pls_per_ch * spp->nchs;

    spp->tt_luns = spp->luns_per_ch * spp->nchs;

    /* line is special, put it at the end */
    spp->blks_per_line = spp->tt_luns * spp->pls_per_lun; /* TODO: to fix under multiplanes */

    spp->pgs_per_line = spp->blks_per_line * spp->pgs_per_blk;
    spp->secs_per_line = spp->pgs_per_line * spp->secs_per_pg;
    spp->tt_lines = spp->blks_per_lun; /* TODO: to fix under multiplanes */

    spp->gc_thres_pcent = n->bb_params.gc_thres_pcent/100.0;
    spp->gc_thres_lines = (int)((1 - spp->gc_thres_pcent) * spp->tt_lines);
    spp->gc_thres_pcent_high = n->bb_params.gc_thres_pcent_high/100.0;
    spp->gc_thres_lines_high = (int)((1 - spp->gc_thres_pcent_high) * spp->tt_lines);
    spp->enable_gc_delay = true;


    spp->gc_thres_lines_for_Buddy = (int)((1 - spp->gc_thres_pcent) * spp->blks_per_pl * 4);
    spp->gc_thres_lines_high_for_Buddy = (int)((1 - spp->gc_thres_pcent_high)  * spp->blks_per_pl * 4); // GC threshodld for plane.

    spp->large_superblock_size = spp->pls_per_lun;
    spp->medium_superblock_size = spp->large_superblock_size/2;
    spp->small_superblock_size = spp->medium_superblock_size/2;

    check_params(spp);
}

static void ssd_init_nand_page(struct nand_page *pg, struct ssdparams *spp)
{
    pg->nsecs = spp->secs_per_pg;
    pg->sec = g_malloc0(sizeof(nand_sec_status_t) * pg->nsecs);
    for (int i = 0; i < pg->nsecs; i++) {
        pg->sec[i] = SEC_FREE;
    }
    pg->status = PG_FREE;
}

static void ssd_init_nand_blk(struct nand_block *blk, struct ssdparams *spp)
{
    blk->npgs = spp->pgs_per_blk;
    blk->pg = g_malloc0(sizeof(struct nand_page) * blk->npgs);
    for (int i = 0; i < blk->npgs; i++) {
        ssd_init_nand_page(&blk->pg[i], spp);
    }
    blk->ipc = 0;
    blk->vpc = 0;
    blk->erase_cnt = 0;
    blk->wp = 0;
}

static void ssd_init_nand_plane(struct nand_plane *pl, struct ssdparams *spp)
{
    pl->nblks = spp->blks_per_pl;
    pl->blk = g_malloc0(sizeof(struct nand_block) * pl->nblks);
    for (int i = 0; i < pl->nblks; i++) {
        ssd_init_nand_blk(&pl->blk[i], spp);
    }
}

static void ssd_init_nand_lun(struct nand_lun *lun, struct ssdparams *spp)
{
    lun->npls = spp->pls_per_lun;
    lun->pl = g_malloc0(sizeof(struct nand_plane) * lun->npls);
    for (int i = 0; i < lun->npls; i++) {
        ssd_init_nand_plane(&lun->pl[i], spp);
    }
    lun->next_lun_avail_time = 0;
    lun->busy = false;
}

static void ssd_init_ch(struct ssd_channel *ch, struct ssdparams *spp)
{
    ch->nluns = spp->luns_per_ch;
    ch->lun = g_malloc0(sizeof(struct nand_lun) * ch->nluns);
    for (int i = 0; i < ch->nluns; i++) {
        ssd_init_nand_lun(&ch->lun[i], spp);
    }
    ch->next_ch_avail_time = 0;
    ch->busy = 0;
}

static inline uint8_t get_lpn_mask(struct ssd *ssd, uint64_t lpn)
{
    ftl_assert(lpn < ssd->sp.tt_pgs);
    return ssd->cb_lpn_mask[lpn];
}

static inline uint8_t cb_get_lpn_write_mask(struct ssd *ssd,
                                            uint64_t lpn,
                                            uint64_t lba,
                                            int nsecs)
{
    uint64_t spg = ssd->sp.secs_per_pg;
    uint64_t half = spg / 2;
    uint64_t req_first = lba;
    uint64_t req_last = lba + nsecs - 1;
    uint64_t lpn_first = lpn * spg;
    uint64_t lpn_mid = lpn_first + half;
    uint64_t lpn_last = lpn_first + spg - 1;
    uint8_t mask = 0;

    if (req_first <= lpn_mid - 1 && req_last >= lpn_first) {
        mask |= 1;
    }
    if (req_first <= lpn_last && req_last >= lpn_mid) {
        mask |= 2;
    }

    return mask;
}


static inline void set_lpn_mask(struct ssd *ssd, uint64_t lpn, uint8_t mask)
{
    ftl_assert(lpn < ssd->sp.tt_pgs);
    ssd->cb_lpn_mask[lpn] = mask;
}

static void ssd_init_maptbl(struct ssd *ssd)
{
    struct ssdparams *spp = &ssd->sp;
    ssd->maptbl = g_malloc0(sizeof(struct ppa) * spp->tt_pgs);
    ssd->cb_lpn_mask = g_malloc0(sizeof(uint8_t) * spp->tt_pgs);
    for (int i = 0; i < spp->tt_pgs; i++) {
        ssd->maptbl[i].ppa = UNMAPPED_PPA;
        ssd->maptbl[i].lineptr = NULL;
        ssd->cb_lpn_mask[i] = 0;
    }
}

static void ssd_init_rmap(struct ssd *ssd)
{
    struct ssdparams *spp = &ssd->sp;

    ssd->rmap = g_malloc0(sizeof(uint64_t) * spp->tt_pgs);
    ssd->cb_rmap_hi = g_malloc0(sizeof(uint64_t) * spp->tt_pgs);
    ssd->cb_valid_mask = g_malloc0(sizeof(uint8_t) * spp->tt_pgs);
    for (int i = 0; i < spp->tt_pgs; i++) {
        ssd->rmap[i] = INVALID_LPN;
        ssd->cb_rmap_hi[i] = INVALID_LPN;
        ssd->cb_valid_mask[i] = 0;
    }
}

void ssd_init(FemuCtrl *n)
{
    struct ssd *ssd = n->ssd;
    struct ssdparams *spp = &ssd->sp;

    ftl_assert(ssd);
    ssd->n = n;

    ssd_init_params(spp, n);

    /* initialize ssd internal layout architecture */
    ssd->ch = g_malloc0(sizeof(struct ssd_channel) * spp->nchs);
    for (int i = 0; i < spp->nchs; i++) {
        ssd_init_ch(&ssd->ch[i], spp);
    }

    /* initialize maptbl */
    ssd_init_maptbl(ssd);

    /* initialize rmap */
    ssd_init_rmap(ssd);

    /* initialize all the lines */
   

    if (ssd->sp.enable_Buddy)
    {
        ssd_init_lines_for_Buddy(ssd);
    }
    else
    {
        ssd_init_lines(ssd);
    }

    /* FDP vs non-FDP init path */
    ssd->fdp_enabled = (n->subsys != NULL &&
                        n->subsys->params.fdp.enabled);
    ssd->fdp_debug = (getenv("FEMU_FDP_DEBUG") != NULL);

    if (ssd->fdp_enabled) {
        ssd_init_fdp_params(spp, n);
        ftl_log("FDP: initializing reclaim groups\n");
        femu_fdp_ssd_init_reclaim_group(n, ssd);
        ftl_log("FDP: initializing RU handles\n");
        femu_fdp_ssd_init_ru_handles(n, ssd);
        ftl_log("FDP: init complete (nrg=%lu, nruhs=%lu)\n",
                ssd->nrg, ssd->nruhs);
    } else {
        /* non-FDP: use single write pointer */
        if (ssd->sp.enable_Buddy)
        {
            ssd_init_write_pointer_for_Buddy(ssd);
        }
        else
        {
            ssd_init_write_pointer(ssd);
        }
    }

    qemu_thread_create(&ssd->ftl_thread, "FEMU-FTL-Thread", ftl_thread, n,
                       QEMU_THREAD_JOINABLE);
}

static inline bool valid_ppa(struct ssd *ssd, struct ppa *ppa)
{
    struct ssdparams *spp = &ssd->sp;
    int ch = ppa->g.ch;
    int lun = ppa->g.lun;
    int pl = ppa->g.pl;
    int blk = ppa->g.blk;
    int pg = ppa->g.pg;
    int sec = ppa->g.sec;

    if (ch >= 0 && ch < spp->nchs && lun >= 0 && lun < spp->luns_per_ch && pl >=
        0 && pl < spp->pls_per_lun && blk >= 0 && blk < spp->blks_per_pl && pg
        >= 0 && pg < spp->pgs_per_blk && sec >= 0 && sec < spp->secs_per_pg)
        return true;

    return false;
}

static inline bool valid_lpn(struct ssd *ssd, uint64_t lpn)
{
    return (lpn < ssd->sp.tt_pgs);
}

static inline bool mapped_ppa(struct ppa *ppa)
{
    return !(ppa->ppa == UNMAPPED_PPA);
}

static inline struct ssd_channel *get_ch(struct ssd *ssd, struct ppa *ppa)
{
    return &(ssd->ch[ppa->g.ch]);
}

static inline struct nand_lun *get_lun(struct ssd *ssd, struct ppa *ppa)
{
    struct ssd_channel *ch = get_ch(ssd, ppa);
    return &(ch->lun[ppa->g.lun]);
}

static inline struct nand_plane *get_pl(struct ssd *ssd, struct ppa *ppa)
{
    struct nand_lun *lun = get_lun(ssd, ppa);
    return &(lun->pl[ppa->g.pl]);
}

static inline struct nand_block *get_blk(struct ssd *ssd, struct ppa *ppa)
{
    struct nand_plane *pl = get_pl(ssd, ppa);
    return &(pl->blk[ppa->g.blk]);
}

static inline struct line *get_line(struct ssd *ssd, struct ppa *ppa)
{
    if (ssd->sp.enable_Buddy) return ppa->lineptr;
    return &(ssd->lm.lines[ppa->g.blk]);
}


static inline struct nand_page *get_pg(struct ssd *ssd, struct ppa *ppa)
{
    struct nand_block *blk = get_blk(ssd, ppa);
    return &(blk->pg[ppa->g.pg]);
}


static void check_multiplane_ppas(struct ssd *ssd, struct ppa *ppa_list, int nplanes)
{
   // struct ssdparams *spp = &ssd->sp;

    ftl_assert(ppa_list != NULL);
    ftl_assert(nplanes > 0);
    ftl_assert(nplanes <= ssd->sp.pls_per_lun);

    for (int i = 0; i < nplanes; i++) {
       // ftl_assert(valid_ppa(ssd, &ppa_list[i]));

        ftl_assert(ppa_list[i].g.ch  == ppa_list[0].g.ch);
        ftl_assert(ppa_list[i].g.lun == ppa_list[0].g.lun);
        ftl_assert(ppa_list[i].g.blk == ppa_list[0].g.blk);
        ftl_assert(ppa_list[i].g.pg  == ppa_list[0].g.pg);

        for (int j = i + 1; j < nplanes; j++) {
            ftl_assert(ppa_list[i].g.pl != ppa_list[j].g.pl);
        }
    }
}


static uint64_t ssd_advance_multiplane_status(struct ssd *ssd, struct ppa *ppa_list, int nplanes, struct nand_cmd *ncmd)
{

    ftl_assert(ncmd != NULL);
    check_multiplane_ppas(ssd, ppa_list, nplanes);
    int c = ncmd->cmd;
    uint64_t cmd_stime = (ncmd->stime == 0) ? \
        qemu_clock_get_ns(QEMU_CLOCK_REALTIME) : ncmd->stime;
    uint64_t nand_stime, nand_etime, ch_stime, ch_etime;
    struct ssdparams *spp = &ssd->sp;
    struct nand_lun *lun = get_lun(ssd, &ppa_list[0]);
    struct ssd_channel *ch = get_ch(ssd, &ppa_list[0]);
    uint64_t lat = 0;


    switch (c)
    {
        case NAND_READ:
            if (ssd->sp.enbale_copyback && ncmd->type == GC_IO)
            {
                nand_stime =  (lun->next_lun_avail_time < cmd_stime) ? cmd_stime : \
                     lun->next_lun_avail_time;// add chip time only
                nand_etime  = nand_stime + spp->pg_rd_lat;
                lun->next_lun_avail_time = nand_etime;
                lat = nand_etime - cmd_stime;
            }
            else
            {
                nand_stime = (lun->next_lun_avail_time < cmd_stime) ? cmd_stime : \
                            lun->next_lun_avail_time;
                nand_etime = nand_stime + spp->pg_rd_lat;
                ch_stime = (ch->next_ch_avail_time < nand_etime) ? nand_etime : ch->next_ch_avail_time;
                ch_etime = ch_stime + spp->ch_xfer_lat * nplanes;
                ch->next_ch_avail_time = ch_etime;
                lun->next_lun_avail_time = nand_etime;
                lat = ch_etime - cmd_stime;
            }
            break;
        case NAND_WRITE:
            if (ssd->sp.enbale_copyback && ncmd->type == GC_IO)
            {
                nand_stime =  (lun->next_lun_avail_time < cmd_stime) ? cmd_stime : \
                     lun->next_lun_avail_time;// add chip time only
                nand_etime  = nand_stime + spp->pg_wr_lat;
                lun->next_lun_avail_time = nand_etime;
                lat = nand_etime - cmd_stime;
            }
            else
            {
                ch_stime = (ch->next_ch_avail_time < cmd_stime) ? cmd_stime : ch->next_ch_avail_time;
                ch_etime = ch_stime + spp->ch_xfer_lat * nplanes;
                ch->next_ch_avail_time = ch_etime;
                nand_stime = (lun->next_lun_avail_time < ch_etime) ? ch_etime : lun->next_lun_avail_time;
                nand_etime = nand_stime + spp->pg_wr_lat;
                lun->next_lun_avail_time = nand_etime;
                lat = nand_etime - cmd_stime;
            }
            break;
        case NAND_ERASE:
            nand_stime = (lun->next_lun_avail_time < cmd_stime) ? cmd_stime : \
                         lun->next_lun_avail_time;
            nand_etime = nand_stime + spp->blk_er_lat;
            lun->next_lun_avail_time = nand_etime;
            lat = nand_etime - cmd_stime;
            break;
        default:
            ftl_err("Unsupported NAND command: 0x%x\n", c);
    }
    return lat;
}

static uint64_t ssd_advance_status(struct ssd *ssd, struct ppa *ppa, struct
        nand_cmd *ncmd)
{
    int c = ncmd->cmd;
    uint64_t cmd_stime = (ncmd->stime == 0) ? \
        qemu_clock_get_ns(QEMU_CLOCK_REALTIME) : ncmd->stime;
    uint64_t nand_stime;
    struct ssdparams *spp = &ssd->sp;
    struct nand_lun *lun = get_lun(ssd, ppa);
    uint64_t lat = 0;

    switch (c) {
    case NAND_READ:
        /* read: perform NAND cmd first */
        nand_stime = (lun->next_lun_avail_time < cmd_stime) ? cmd_stime : \
                     lun->next_lun_avail_time;
        lun->next_lun_avail_time = nand_stime + spp->pg_rd_lat;
        lat = lun->next_lun_avail_time - cmd_stime;
#if 0
        lun->next_lun_avail_time = nand_stime + spp->pg_rd_lat;

        /* read: then data transfer through channel */
        chnl_stime = (ch->next_ch_avail_time < lun->next_lun_avail_time) ? \
            lun->next_lun_avail_time : ch->next_ch_avail_time;
        ch->next_ch_avail_time = chnl_stime + spp->ch_xfer_lat;

        lat = ch->next_ch_avail_time - cmd_stime;
#endif
        break;

    case NAND_WRITE:
        /* write: transfer data through channel first */
        nand_stime = (lun->next_lun_avail_time < cmd_stime) ? cmd_stime : \
                     lun->next_lun_avail_time;
        if (ncmd->type == USER_IO) {
            lun->next_lun_avail_time = nand_stime + spp->pg_wr_lat;
        } else {
            lun->next_lun_avail_time = nand_stime + spp->pg_wr_lat;
        }
        lat = lun->next_lun_avail_time - cmd_stime;

#if 0
        chnl_stime = (ch->next_ch_avail_time < cmd_stime) ? cmd_stime : \
                     ch->next_ch_avail_time;
        ch->next_ch_avail_time = chnl_stime + spp->ch_xfer_lat;

        /* write: then do NAND program */
        nand_stime = (lun->next_lun_avail_time < ch->next_ch_avail_time) ? \
            ch->next_ch_avail_time : lun->next_lun_avail_time;
        lun->next_lun_avail_time = nand_stime + spp->pg_wr_lat;

        lat = lun->next_lun_avail_time - cmd_stime;
#endif
        break;

    case NAND_ERASE:
        /* erase: only need to advance NAND status */
        nand_stime = (lun->next_lun_avail_time < cmd_stime) ? cmd_stime : \
                     lun->next_lun_avail_time;
        lun->next_lun_avail_time = nand_stime + spp->blk_er_lat;

        lat = lun->next_lun_avail_time - cmd_stime;
        break;

    default:
        ftl_err("Unsupported NAND command: 0x%x\n", c);
    }

    return lat;
}

/* update SSD status about one page from PG_VALID -> PG_INVALID */
static void mark_page_invalid(struct ssd *ssd, struct ppa *ppa)
{
    struct line_mgmt *lm = &ssd->lm;
    struct ssdparams *spp = &ssd->sp;
    struct nand_block *blk = NULL;
    struct nand_page *pg = NULL;
    bool was_full_line = false;
    struct line *line;

    /* update corresponding page status */
    pg = get_pg(ssd, ppa);
    ftl_assert(pg->status == PG_VALID);
    pg->status = PG_INVALID;

    /* update corresponding block status */
    blk = get_blk(ssd, ppa);
    ftl_assert(blk->ipc >= 0 && blk->ipc < spp->pgs_per_blk);
    blk->ipc++;
    ftl_assert(blk->vpc > 0 && blk->vpc <= spp->pgs_per_blk);
    blk->vpc--;

    /* update corresponding line status */

    if (ssd->sp.enable_Buddy)
    {
        lm = &ssd->pm[ppa->g.ch][ppa->g.lun].lm;
        line = ppa->lineptr;
        ftl_assert(line != NULL);
        ftl_assert(line->ipc >= 0 && line->ipc < line->line_size * spp->pgs_per_blk);
        if (line->vpc == line->line_size * spp->pgs_per_blk) {
            ftl_assert(line->ipc == 0);
            was_full_line = true;
        }
        line->ipc++;
        ftl_assert(line->vpc > 0 && line->vpc <= line->line_size * spp->pgs_per_blk);

        if(line->line_size == ssd->sp.large_superblock_size)
        {
            /* Adjust the position of the victime line in the pq under over-writes */
            if (line->pos) 
            {
                pqueue_change_priority(lm->victim_large_line_pq, line->vpc - 1, line);
            }
            else
            {
                line->vpc--;
            }
            if (was_full_line) {
                /* move line: "full" -> "victim" */
                QTAILQ_REMOVE(&lm->full_large_line_list, line, entry);
                line->buddy_state = Buddy_Line_Victim;
                lm->full_large_line_cnt--;
                pqueue_insert(lm->victim_large_line_pq, line);
                lm->victim_large_line_cnt++;
            }

        }
        else if (line->line_size == ssd->sp.medium_superblock_size)
        {
            /* Adjust the position of the victime line in the pq under over-writes */
            if (line->pos) 
            {
                pqueue_change_priority(lm->victim_medium_line_pq, line->vpc - 1, line);
            }
            else
            {
                line->vpc--;
            }
            if (was_full_line) {
                /* move line: "full" -> "victim" */
                QTAILQ_REMOVE(&lm->full_medium_line_list, line, entry);
                line->buddy_state = Buddy_Line_Victim;
                lm->full_medium_line_cnt--;
                pqueue_insert(lm->victim_medium_line_pq, line);
                lm->victim_medium_line_cnt++;
            }
        }
        else 
        {
            if (line->pos) 
            {
                pqueue_change_priority(lm->victim_small_line_pq, line->vpc - 1, line);
            }
            else
            {
                line->vpc--;
            }
            if (was_full_line) {
                /* move line: "full" -> "victim" */
                QTAILQ_REMOVE(&lm->full_small_line_list, line, entry);
                line->buddy_state = Buddy_Line_Victim;
                lm->full_small_line_cnt--;
                pqueue_insert(lm->victim_small_line_pq, line);
                lm->victim_small_line_cnt++;
            }
        }
    }
    else
    {
        line = get_line(ssd, ppa);
        ftl_assert(line->ipc >= 0 && line->ipc < spp->pgs_per_line);
        if (line->vpc == spp->pgs_per_line) {
            ftl_assert(line->ipc == 0);
            was_full_line = true;
        }
        line->ipc++;
        ftl_assert(line->vpc > 0 && line->vpc <= spp->pgs_per_line);
        /* Adjust the position of the victime line in the pq under over-writes */
        if (line->pos) {
            /* Note that line->vpc will be updated by this call */
            pqueue_change_priority(lm->victim_line_pq, line->vpc - 1, line);
        } else {
            line->vpc--;
        }

        if (was_full_line) {
            /* move line: "full" -> "victim" */
            QTAILQ_REMOVE(&lm->full_line_list, line, entry);
            lm->full_line_cnt--;
            pqueue_insert(lm->victim_line_pq, line);
            lm->victim_line_cnt++;
        }
    }
   
}

static void mark_page_valid(struct ssd *ssd, struct ppa *ppa)
{
    struct nand_block *blk = NULL;
    struct nand_page *pg = NULL;
    struct line *line;

    /* update page status */
    pg = get_pg(ssd, ppa);
    ftl_assert(pg->status == PG_FREE);
    pg->status = PG_VALID;

    /* update corresponding block status */
    blk = get_blk(ssd, ppa);
    ftl_assert(blk->vpc >= 0 && blk->vpc < ssd->sp.pgs_per_blk);
    blk->vpc++;

    /* update corresponding line status */
    line = get_line(ssd, ppa);
    ftl_assert(line->vpc >= 0 && line->vpc < line->line_size * ssd->sp.pgs_per_blk);
    line->vpc++;
}

static void mark_block_free(struct ssd *ssd, struct ppa *ppa)
{
    struct ssdparams *spp = &ssd->sp;
    struct nand_block *blk = get_blk(ssd, ppa);
    struct nand_page *pg = NULL;

    for (int i = 0; i < spp->pgs_per_blk; i++) {
        /* reset page status */
        pg = &blk->pg[i];
        ftl_assert(pg->nsecs == spp->secs_per_pg);
        pg->status = PG_FREE;
    }

    /* reset block status */
    ftl_assert(blk->npgs == spp->pgs_per_blk);
    blk->ipc = 0;
    blk->vpc = 0;
    blk->erase_cnt++;
}

static void gc_read_page(struct ssd *ssd, struct ppa *ppa)
{
    /* advance ssd status, we don't care about how long it takes */
    if (ssd->sp.enable_gc_delay) {
        struct nand_cmd gcr;
        gcr.type = GC_IO;
        gcr.cmd = NAND_READ;
        gcr.stime = 0;
        ssd_advance_status(ssd, ppa, &gcr);
    }
}

static bool same_mp_key(struct ppa *a, struct ppa *b)
{
    return a->g.ch  == b->g.ch &&
           a->g.lun == b->g.lun &&
           a->g.blk == b->g.blk &&
           a->g.pg  == b->g.pg &&
           a->g.pl  != b->g.pl;
}

static void cb_mark_subpage_invalid(struct ssd *ssd, struct ppa *ppa)
{
    uint64_t pgidx = ppa2pgidx(ssd, ppa);
    struct ppa base = *ppa;

    set_rmap_ent(ssd, INVALID_LPN, ppa);

    if (ssd->cb_valid_mask[pgidx] != 0) {
        return;
    }

    base.g.sec = 0;
    mark_page_invalid(ssd, &base);
}

static void gc_read_page_for_Buddy(struct ssd *ssd, struct ppa *ppa_list, int current_ppa_idx)
{
    /* advance ssd status, we don't care about how long it takes */
    bool addressed[MAX_SUBREQ_NUM] = {false};
    struct ppa mp_ppa_list[MAX_PLANE];
    int unaddress = current_ppa_idx;
     while (unaddress > 0)
        {
            int mp_size = 0;
            for (int i = 0 ; i < current_ppa_idx; i++)
            {
                if (addressed[i]) continue;
                if (mp_size == 0)
                {
                    mp_ppa_list[mp_size++] = ppa_list[i];
                    addressed[i] = true;
                    continue;
                }
                if (same_mp_key(&mp_ppa_list[0], &ppa_list[i])) 
                {
                    mp_ppa_list[mp_size++] = ppa_list[i];
                    addressed[i] = true;
                }
                if (mp_size == ssd->sp.pls_per_lun) break;
            }
           
             if (ssd->sp.enable_gc_delay) {
            struct nand_cmd gcr;
            gcr.type = GC_IO;
            gcr.cmd = NAND_READ;
            gcr.stime = 0;
            ssd_advance_multiplane_status(ssd, mp_ppa_list, mp_size, &gcr);
             }  
            unaddress -= mp_size;
        }
}

static void gc_write_page_for_Buddy_supercopyback(struct ssd *ssd,
                                             struct ppa *old_ppa_list,
                                             int size)
{
    struct ppa new_ppa;
    struct nand_lun *new_lun;
    struct ppa ppa_list[MAX_SUBREQ_NUM], mp_ppa_list[MAX_PLANE];
    bool addressed[MAX_SUBREQ_NUM] = {false};
    uint64_t full_lpn[MAX_SUBREQ_NUM * 2];
    uint64_t partial_lpn[MAX_SUBREQ_NUM * 2];
    int full_cnt = 0;
    int partial_cnt = 0;
    int current_ppa_idx = 0;
    int unaddress = 0;
    int mp_size = 0;
    int half = ssd->sp.secs_per_pg / 2;
    int gc_size = ssd->sp.large_superblock_size;

    if (ssd->sp.baseline_small) {
        gc_size = ssd->sp.small_superblock_size;
    }

    for (int i = 0; i < size; i++) {
        struct ppa lo = old_ppa_list[i];
        struct ppa hi = old_ppa_list[i];
        uint64_t pgidx;
        uint64_t lpn;
        lo.g.sec = 0;
        hi.g.sec = half;
        pgidx = ppa2pgidx(ssd, &lo);
        if (ssd->cb_valid_mask[pgidx] & 1) {
            lpn = get_rmap_ent(ssd, &lo);
            if (lpn != INVALID_LPN) {
                ftl_assert(valid_lpn(ssd, lpn));
                if (ssd->cb_lpn_mask[lpn] == 1 || ssd->cb_lpn_mask[lpn] == 2) {
                    partial_lpn[partial_cnt++] = lpn;
                } else {
                    full_lpn[full_cnt++] = lpn;
                }
            }
        }

        if (ssd->cb_valid_mask[pgidx] & 2) {
            lpn = get_rmap_ent(ssd, &hi);
            if (lpn != INVALID_LPN) {
                ftl_assert(valid_lpn(ssd, lpn));
                if (ssd->cb_lpn_mask[lpn] == 1 || ssd->cb_lpn_mask[lpn] == 2) {
                    partial_lpn[partial_cnt++] = lpn;
                } else {
                    full_lpn[full_cnt++] = lpn;
                }
            }
        }

        if (ssd->cb_valid_mask[pgidx] != 0) {
            mark_page_invalid(ssd, &lo);
            set_rmap_ent(ssd, INVALID_LPN, &lo);
            set_rmap_ent(ssd, INVALID_LPN, &hi);
        }
    }

    int packed_pages = (partial_cnt + 1) / 2;
    int saved_pages = partial_cnt / 2;
    ssd->buddy_gc_write_pages += full_cnt + packed_pages;
    ssd->copyback_gc_full_lpn += full_cnt;
    ssd->copyback_gc_partial_lpn += partial_cnt;
    ssd->copyback_gc_packed_pages += packed_pages;
    ssd->copyback_gc_saved_pages += saved_pages;
    ftl_log("COPYBACK_GC full=%d partial=%d packed_pages=%d saved_pages=%d "
            "total_full=%"PRIu64" total_partial=%"PRIu64" "
            "total_packed=%"PRIu64" total_saved=%"PRIu64"\n",
            full_cnt, partial_cnt, packed_pages, saved_pages,
            ssd->copyback_gc_full_lpn, ssd->copyback_gc_partial_lpn,
            ssd->copyback_gc_packed_pages, ssd->copyback_gc_saved_pages);

    for (int i = 0; i < full_cnt; i++) {
        uint64_t lpn = full_lpn[i];

        new_ppa = get_new_page_for_Buddy(ssd, lpn, gc_size);
        new_ppa.g.sec = 0;

        set_maptbl_ent(ssd, lpn, &new_ppa);
        set_rmap_ent(ssd, lpn, &new_ppa);

        mark_page_valid(ssd, &new_ppa);
        ssd_advance_write_pointer_for_Buddy(ssd, new_ppa,
                                            new_ppa.lineptr->line_size);

        ftl_assert(current_ppa_idx < MAX_SUBREQ_NUM);
        ppa_list[current_ppa_idx++] = new_ppa;
    }

    for (int i = 0; i < partial_cnt; i += 2) {
        uint64_t lpn0 = partial_lpn[i];
        bool has_lpn1 = (i + 1 < partial_cnt);
        uint64_t lpn1 = has_lpn1 ? partial_lpn[i + 1] : INVALID_LPN;

        new_ppa = get_new_page_for_Buddy(ssd, lpn0, gc_size);
        new_ppa.g.sec = 0;

        set_maptbl_ent(ssd, lpn0, &new_ppa);
        set_rmap_ent(ssd, lpn0, &new_ppa);

        if (has_lpn1) {
            struct ppa hi_ppa = new_ppa;

            hi_ppa.g.sec = half;
            set_maptbl_ent(ssd, lpn1, &hi_ppa);
            set_rmap_ent(ssd, lpn1, &hi_ppa);
        }

        mark_page_valid(ssd, &new_ppa);
        ssd_advance_write_pointer_for_Buddy(ssd, new_ppa,
                                            new_ppa.lineptr->line_size);

        ftl_assert(current_ppa_idx < MAX_SUBREQ_NUM);
        ppa_list[current_ppa_idx++] = new_ppa;
    }

    unaddress = current_ppa_idx;
    while (unaddress > 0) {
        mp_size = 0;

        for (int i = 0; i < current_ppa_idx; i++) {
            if (addressed[i]) {
                continue;
            }

            if (mp_size == 0) {
                mp_ppa_list[mp_size++] = ppa_list[i];
                addressed[i] = true;
                continue;
            }

            if (same_mp_key(&mp_ppa_list[0], &ppa_list[i])) {
                mp_ppa_list[mp_size++] = ppa_list[i];
                addressed[i] = true;
            }

            if (mp_size == ssd->sp.pls_per_lun) {
                break;
            }
        }

        if (ssd->sp.enable_gc_delay) {
            struct nand_cmd gcw;

            gcw.type = GC_IO;
            gcw.cmd = NAND_WRITE;
            gcw.stime = 0;

            ssd_advance_multiplane_status(ssd, mp_ppa_list, mp_size, &gcw);
            new_lun = get_lun(ssd, &mp_ppa_list[0]);
            new_lun->gc_endtime = new_lun->next_lun_avail_time;
        }

        unaddress -= mp_size;
    }
}

static void gc_write_page_for_Buddy(struct ssd *ssd, struct ppa *old_ppa_list, int size)
{

    if (ssd->sp.enbale_copyback) { // supercopyback
        gc_write_page_for_Buddy_supercopyback(ssd, old_ppa_list, size);
        return;
    }
    struct ppa new_ppa;
    struct nand_lun *new_lun;
    struct ppa ppa_list[MAX_SUBREQ_NUM], mp_ppa_list[MAX_PLANE];
    bool addressed[MAX_SUBREQ_NUM] = {false};
    int mp_size = 0, current_ppa_idx = 0, unaddress = 0;
    int gc_size = ssd->sp.large_superblock_size;
    if (ssd->sp.baseline_small)  gc_size = ssd->sp.small_superblock_size;
    ssd->buddy_gc_write_pages += size;
    for (int i = 0 ; i < size; i++)
    {
        uint64_t lpn = get_rmap_ent(ssd, &old_ppa_list[i]);
        ftl_assert(valid_lpn(ssd, lpn));
        mark_page_invalid(ssd, &old_ppa_list[i]);
        set_rmap_ent(ssd, INVALID_LPN, &old_ppa_list[i]);
        new_ppa = get_new_page_for_Buddy(ssd, lpn, gc_size);
        set_maptbl_ent(ssd, lpn, &new_ppa);
        set_rmap_ent(ssd, lpn, &new_ppa);
        mark_page_valid(ssd, &new_ppa);
        ssd_advance_write_pointer_for_Buddy(ssd,new_ppa,new_ppa.lineptr->line_size);
        ppa_list[current_ppa_idx++] = new_ppa;
    }
    unaddress = current_ppa_idx;
    while (unaddress > 0)
    {
        mp_size = 0;
        for (int i = 0 ; i < current_ppa_idx; i++)
        {
            if (addressed[i]) continue;
            if (mp_size == 0)
            {
                mp_ppa_list[mp_size++] = ppa_list[i];
                addressed[i] = true;
                continue;
            }
            if (same_mp_key(&mp_ppa_list[0], &ppa_list[i])) 
            {
                mp_ppa_list[mp_size++] = ppa_list[i];
                addressed[i] = true;
            }
            if (mp_size == ssd->sp.pls_per_lun) break;
        }
         if (ssd->sp.enable_gc_delay) {
        struct nand_cmd gcw;
        gcw.type = GC_IO;
        gcw.cmd = NAND_WRITE;
        gcw.stime = 0;
        ssd_advance_multiplane_status(ssd, mp_ppa_list, mp_size, &gcw);
        new_lun = get_lun(ssd, &new_ppa);
        new_lun->gc_endtime = new_lun->next_lun_avail_time;
         }  
         unaddress -= mp_size;
    }
    //to check
}

/* move valid page data (already in DRAM) from victim line to a new page */
static uint64_t gc_write_page(struct ssd *ssd, struct ppa *old_ppa)
{
    struct ppa new_ppa;
    struct nand_lun *new_lun;
    uint64_t lpn = get_rmap_ent(ssd, old_ppa);

    ftl_assert(valid_lpn(ssd, lpn));

    new_ppa = get_new_page(ssd);
    /* update maptbl */
    set_maptbl_ent(ssd, lpn, &new_ppa);
    /* update rmap */
    set_rmap_ent(ssd, lpn, &new_ppa);

    mark_page_valid(ssd, &new_ppa);

    /* need to advance the write pointer here */
    ssd_advance_write_pointer(ssd);

    if (ssd->sp.enable_gc_delay) {
        struct nand_cmd gcw;
        gcw.type = GC_IO;
        gcw.cmd = NAND_WRITE;
        gcw.stime = 0;
        ssd_advance_status(ssd, &new_ppa, &gcw);
    }

    /* advance per-ch gc_endtime as well */
#if 0
    new_ch = get_ch(ssd, &new_ppa);
    new_ch->gc_endtime = new_ch->next_ch_avail_time;
#endif

    new_lun = get_lun(ssd, &new_ppa);
    new_lun->gc_endtime = new_lun->next_lun_avail_time;

    return 0;
}

static struct line *select_victim_line(struct ssd *ssd, bool force)
{
    struct line_mgmt *lm = &ssd->lm;
    struct line *victim_line = NULL;

    victim_line = pqueue_peek(lm->victim_line_pq);
    if (!victim_line) {
        return NULL;
    }

    if (!force && victim_line->ipc < ssd->sp.pgs_per_line / 8) {
        return NULL;
    }

    pqueue_pop(lm->victim_line_pq);
    victim_line->pos = 0;
    lm->victim_line_cnt--;

    /* victim_line is a danggling node now */
    return victim_line;
}

static int buddy_line_capacity(struct ssd *ssd, struct line *line)
{
    return line->line_size * ssd->sp.pgs_per_blk;
}

static bool buddy_line_has_lower_valid_ratio(struct ssd *ssd,
                                             struct line *a,
                                             struct line *b)
{
    int cap_a = buddy_line_capacity(ssd, a);
    int cap_b = buddy_line_capacity(ssd, b);
    return (uint64_t)a->vpc * cap_b < (uint64_t)b->vpc * cap_a;
}


static int plan_plus_small_group_ready_score(struct ssd *ssd,
                                             struct line_mgmt *lm,
                                             struct line *candidate)
{
    int large_id = candidate->id / 4;
    int small_base = large_id * 4;
    int score = 0;

    for (int i = 0; i < 4; i++) {
        struct line *small = &lm->small_lines[small_base + i];

        if (small == candidate) {
            score++;
        } else if (small->buddy_state == Buddy_Line_Free ||
                   small->buddy_state == Buddy_Line_Unused) {
            score++;
        }
    }

    return score;
}

static bool plan_plus_better_small_victim(struct ssd *ssd,
                                          struct line_mgmt *lm,
                                          struct line *cand,
                                          struct line *best)
{
    int cand_score;
    int best_score;

    if (!cand) {
        return false;
    }

    if (!best) {
        return true;
    }

    cand_score = plan_plus_small_group_ready_score(ssd, lm, cand);
    best_score = plan_plus_small_group_ready_score(ssd, lm, best);

    if (cand_score != best_score) {
        return cand_score > best_score;
    }

    return cand->vpc < best->vpc;
}

static struct line *select_plan_plus_compaction_victim(struct ssd *ssd,
                                                       struct line_mgmt *lm)
{
    struct line *best = NULL;
    struct line *line;
    for (int i = 0; i < lm->tt_small_lines; i++) {
        line = &lm->small_lines[i];
        if (line->buddy_state != Buddy_Line_Victim) {
            continue;
        }

        if (plan_plus_better_small_victim(ssd, lm, line, best)) {
            best = line;
        }
    }
    if (best) {
        return best;
    }
    for (int i = 0; i < lm->tt_small_lines; i++) {
        line = &lm->small_lines[i];
        if (line->buddy_state != Buddy_Line_Full) {
            continue;
        }
        if (plan_plus_better_small_victim(ssd, lm, line, best)) {
            best = line;
        }
    }
    return best;
}


static void remove_selected_buddy_line_from_list_or_pq(struct ssd *ssd,
                                                       struct line_mgmt *lm,
                                                       struct line *line)
{
    if (line->line_size == ssd->sp.small_superblock_size) {
        if (line->buddy_state == Buddy_Line_Victim) {
            pqueue_remove(lm->victim_small_line_pq, line);
            lm->victim_small_line_cnt--;
        } else if (line->buddy_state == Buddy_Line_Full) {
            QTAILQ_REMOVE(&lm->full_small_line_list, line, entry);
            lm->full_small_line_cnt--;
        } else {
            ftl_err("PLAN+ selected invalid small line state=%d id=%d\n",
                    line->buddy_state, line->id);
        }

        line->pos = 0;
        return;
    }

    ftl_err("PLAN+ compaction selected non-small line id=%d size=%d\n",
            line->id, line->line_size);
}


#define EXP_WINDOW_USER_PAGES 8192
#define EXP_FAILED_MAX 64

static struct line *select_victim_line_for_Buddy(struct ssd *ssd, struct ppa *ppa_for_gc, bool force)
{
    struct line_mgmt *lm = &ssd->pm[ppa_for_gc->g.ch][ppa_for_gc->g.lun].lm;
    struct line *victim_large_line = NULL, *victim_medium_line = NULL, *victim_small_line = NULL, *selected_victim_line = NULL;
    int selected_type = 0;
    victim_large_line = pqueue_peek(lm->victim_large_line_pq);
    victim_medium_line = pqueue_peek(lm->victim_medium_line_pq);
    victim_small_line = pqueue_peek(lm->victim_small_line_pq);
    
    bool plan_plus_compact =
    ssd->sp.enable_plan_plus &&
    lm->free_large_line_cnt <=
    lm->tt_large_lines * ssd->sp.plan_plus_reserved_large_pcent / 100;
    if (plan_plus_compact)
    {
        selected_victim_line = select_plan_plus_compaction_victim(ssd, lm);
        if (selected_victim_line)
        {
            remove_selected_buddy_line_from_list_or_pq(ssd, lm, selected_victim_line);
            return selected_victim_line;
        }
        else
        {
             selected_victim_line = victim_large_line;
             if (selected_victim_line)
             {
                 pqueue_pop(lm->victim_large_line_pq);
                lm->victim_large_line_cnt--;
                selected_victim_line->pos = 0;
                return  selected_victim_line;
             }
             return NULL;
        }
    }

    if (victim_large_line)
    {
         selected_victim_line = victim_large_line;
         selected_type = 1;
    }

    if (victim_medium_line)
    {
        if (!selected_victim_line ||
            buddy_line_has_lower_valid_ratio(ssd, victim_medium_line, selected_victim_line)) {
            selected_victim_line = victim_medium_line;
            selected_type = 2;
        }
    }

    if (victim_small_line)
    {
        if (!selected_victim_line ||
            buddy_line_has_lower_valid_ratio(ssd, victim_small_line, selected_victim_line)) {
            selected_victim_line = victim_small_line;
            selected_type = 3;
        }
    }

    if (!selected_victim_line) {
        return NULL;
    }

    // if (!force && selected_victim_line->ipc < buddy_line_capacity(ssd, selected_victim_line) / 8) {
    //     return NULL;
    // }

    if (selected_type == 1) {
    pqueue_pop(lm->victim_large_line_pq);
    lm->victim_large_line_cnt--;
    } else if (selected_type == 2) {
    pqueue_pop(lm->victim_medium_line_pq);
    lm->victim_medium_line_cnt--;
    } else if (selected_type == 3) {
    pqueue_pop(lm->victim_small_line_pq);
    lm->victim_small_line_cnt--;
    } else {
    return NULL;
    }
    selected_victim_line->pos = 0;
    return selected_victim_line;
}


/* here ppa identifies the block we want to clean */
static void clean_one_block(struct ssd *ssd, struct ppa *ppa)
{
    struct ssdparams *spp = &ssd->sp;
    struct nand_page *pg_iter = NULL;
    int cnt = 0;
    for (int pg = 0; pg < spp->pgs_per_blk; pg++) {
        ppa->g.pg = pg;
        pg_iter = get_pg(ssd, ppa);
        /* there shouldn't be any free page in victim blocks */
        ftl_assert(pg_iter->status != PG_FREE);
        if (pg_iter->status == PG_VALID) {
            gc_read_page(ssd, ppa);
            /* delay the maptbl update until "write" happens */
            gc_write_page(ssd, ppa);
            cnt++;
        }
    }
    ftl_assert(get_blk(ssd, ppa)->vpc == cnt);
}

static int clean_one_block_for_Buddy(struct ssd *ssd, struct ppa *ppa, bool is_partial)
{
    struct ssdparams *spp = &ssd->sp;
    struct nand_page *pg_iter = NULL;
    int cnt = 0;
    struct ppa mp_ppa_list[1000];
    int current_ppa_idx = 0;
    // int unaddress = 0;
    for (int pg = 0; pg < spp->pgs_per_blk; pg++) {
        ppa->g.pg = pg;
        pg_iter = get_pg(ssd, ppa);
        /* there shouldn't be any free page in victim blocks */
        ftl_assert(pg_iter->status != PG_FREE);
        if (pg_iter->status == PG_VALID) {
            mp_ppa_list[current_ppa_idx++] = *ppa;
            cnt++;
        }
        if (is_partial && current_ppa_idx == ssd->sp.pls_per_lun)
        {
            break;
        }
    }
    if (!is_partial) 
    {
       ftl_assert(get_blk(ssd, ppa)->vpc == cnt);
    }
    gc_read_page_for_Buddy(ssd, mp_ppa_list, current_ppa_idx);
    /* delay the maptbl update until "write" happens */
    gc_write_page_for_Buddy(ssd, mp_ppa_list, current_ppa_idx);
    return cnt;
}


static void mark_line_free(struct ssd *ssd, struct ppa *ppa)
{
    struct line_mgmt *lm = &ssd->lm;
    struct line *line = get_line(ssd, ppa);
    line->ipc = 0;
    line->vpc = 0;
    /* move this line to free line list */
    QTAILQ_INSERT_TAIL(&lm->free_line_list, line, entry);
    lm->free_line_cnt++;
}

static void try_merge_small_to_large_sp(struct ssd *ssd, struct ppa *ppa, line *line)
{
    struct line_mgmt *lm = &ssd->pm[ppa->g.ch][ppa->g.lun].lm;
    int buddy_line_id, parent_line_id;
   // struct line *line = get_line(ssd, ppa);
    if (line->line_size == ssd->sp.large_superblock_size)
    {
        line->buddy_state = Buddy_Line_Free;
        QTAILQ_INSERT_TAIL(&lm->free_large_line_list, line, entry);
        lm->free_large_line_cnt++;
        ssd->pm[ppa->g.ch][ppa->g.lun].VL_G++;
        return;
    }
    else if (line->line_size == ssd->sp.medium_superblock_size)
    {
        parent_line_id = line->id/2;
        buddy_line_id = (parent_line_id * 2 == line->id) ? line->id + 1 : line->id - 1; // the buddy line id for medium line
        if (lm->medium_lines[buddy_line_id].buddy_state == Buddy_Line_Free)
        {
            lm->medium_lines[buddy_line_id].buddy_state = Buddy_Line_Unused;
            QTAILQ_REMOVE(&lm->free_medium_line_list, &lm->medium_lines[buddy_line_id], entry);
            lm->free_medium_line_cnt--;
            lm->medium_lines[line->id].buddy_state = Buddy_Line_Unused;
            return try_merge_small_to_large_sp(ssd, ppa, &lm->large_lines[parent_line_id]);
        }
        else 
        {
            line->buddy_state = Buddy_Line_Free;
            QTAILQ_INSERT_TAIL(&lm->free_medium_line_list, line, entry);
            lm->free_medium_line_cnt++;
            return;   
        }
    }
    else if (line->line_size == ssd->sp.small_superblock_size)
    {
        parent_line_id = line->id/2;
        buddy_line_id = (parent_line_id * 2 == line->id) ? line->id + 1 : line->id - 1; // the buddy line id for small line
        if (lm->small_lines[buddy_line_id].buddy_state == Buddy_Line_Free)
        {
            lm->small_lines[buddy_line_id].buddy_state = Buddy_Line_Unused;
            QTAILQ_REMOVE(&lm->free_small_line_list, & lm->small_lines[buddy_line_id], entry);
            lm->free_small_line_cnt--;
            lm->small_lines[line->id].buddy_state = Buddy_Line_Unused;
            return try_merge_small_to_large_sp(ssd, ppa, &lm->medium_lines[parent_line_id]);
        }
        else 
        {
            line->buddy_state = Buddy_Line_Free;
            QTAILQ_INSERT_TAIL(&lm->free_small_line_list, line, entry);
            lm->free_small_line_cnt++;
            return;   
        }
    }
    else {
        ftl_err("Invalid line size when trying to merge small line to large line, line id: %d, line size: %d\n", line->id, line->line_size);
    }
}

//add for Buddy

static void mark_line_free_for_Buddy(struct ssd *ssd, struct ppa *ppa)
{
    //struct line_mgmt *lm = &ssd->pm[ppa->g.ch][ppa->g.lun].lm;
    struct line *line = get_line(ssd, ppa);
    line->ipc = 0;
    line->vpc = 0;
    line->pg = 0; // mark the write poninter, need to reset 
    line->pl = line->base_plane_id;
    /* move this line to free line list */
    // Buddy merge
    // if (line->buddy_state == Buddy_Line_Free || line->buddy_state == Buddy_Line_Unused)
    // {// reset write pointer
    //     return;
    // }
   try_merge_small_to_large_sp(ssd, ppa, line);
}



#define EXP_WINDOW 4096
#define EXP_FAILED_MAX 64
#define EXP_IDLE_PENDING_REQ_THRES 2
#define EXP_IDLE_TRAFFIC_MARGIN 1.02

static void buddy_init_expansion_state(struct plane_mananger *pm)
{
    QTAILQ_INIT(&pm->gc_buddy_block_list);
    pm->gc_buddy_block_cnt = 0;

    pm->current_threshold.T1 = 0;
    pm->current_threshold.T2 = 1;
    pm->unsuccessful_threshold_cnt = 0;

    pm->V_arrive = 0;
    pm->V_exe = 0;
    pm->last_V_arrive = 0;
    pm->last_V_exe = 0;

    pm->VL_E = 0;
    pm->VL_G = 0;
    pm->distance = 0;

    pm->write_cnt = 0;

    pm->idle_page_move = 0;
    pm->Total_page_movements_for_gc = 0;
    pm->idle_trigger = 0;
    QTAILQ_INIT(&pm->exp_completion_list);
    pm->last_time = 0;
}

static void buddy_record_completion(struct plane_mananger *pm,
                                    uint64_t complete_time,
                                    double pages)
{
    struct exp_completion *comp;

    if (pages == 0) {
        return;
    }

    comp = g_malloc0(sizeof(*comp));
    comp->complete_time = complete_time;
    comp->pages = pages;

    QTAILQ_INSERT_TAIL(&pm->exp_completion_list, comp, entry);
}

static double buddy_drain_completion(struct plane_mananger *pm,
                                       uint64_t window_end_time)
{
    struct exp_completion *comp, *next;
    double drained_pages = 0;

    QTAILQ_FOREACH_SAFE(comp, &pm->exp_completion_list, entry, next) {
        if (comp->complete_time > window_end_time) {
            continue;
        }

        drained_pages += comp->pages;
        QTAILQ_REMOVE(&pm->exp_completion_list, comp, entry);
        g_free(comp);
    }
    pm->V_exe += drained_pages;
    return drained_pages;
}

static void buddy_reset_expansion_state(struct plane_mananger *pm)
{
    struct expansion_candidate *cand;
    struct exp_completion *comp;

    while ((cand = QTAILQ_FIRST(&pm->gc_buddy_block_list)) != NULL) {
        QTAILQ_REMOVE(&pm->gc_buddy_block_list, cand, entry);
        g_free(cand);
    }

    while ((comp = QTAILQ_FIRST(&pm->exp_completion_list)) != NULL) {
    QTAILQ_REMOVE(&pm->exp_completion_list, comp, entry);
    g_free(comp);
    }

    buddy_init_expansion_state(pm);
}   

static int exp_threshold_cmp(const void *a, const void *b)
{
    const struct exp_threshold *x = a;
    const struct exp_threshold *y = b;

    if (x->T1 < y->T1) return 1;
    if (x->T1 > y->T1) return -1;
    if (x->T2 > y->T2) return 1;
    if (x->T2 < y->T2) return -1;
    return 0;
}

static void buddy_clear_completion_list(struct plane_mananger *pm)
{
    struct exp_completion *comp, *next;

    QTAILQ_FOREACH_SAFE(comp, &pm->exp_completion_list, entry, next) {
        QTAILQ_REMOVE(&pm->exp_completion_list, comp, entry);
        g_free(comp);
    }
}

static void buddy_update_exp_threshold(struct plane_mananger *pm)
{
    int idx;
    if (pm->write_cnt < EXP_WINDOW) {
        return;
    }
    if( pm->last_time == 0) // avoid the first time update when last_time is not set, which may cause large time interval and inaccurate threshold update
    {
        buddy_clear_completion_list(pm);
        pm->last_time = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    }
    else {
        uint64_t current_time = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
        uint64_t time_interval =  current_time - pm->last_time;
        pm->last_time = current_time;
        buddy_drain_completion(pm, current_time);
        pm->last_V_arrive = (double)pm->V_arrive/((time_interval+1.0) / 1000.0);
        pm->last_V_exe = (double)pm->V_exe/((time_interval+1.0) / 1000.0);
        pm->distance = (int64_t)pm->VL_E - (int64_t)pm->VL_G;
        if (pm->distance > 0 && pm->unsuccessful_threshold_cnt > 0) {
            qsort(pm->unsuccessful_threshold, pm->unsuccessful_threshold_cnt,
                    sizeof(pm->unsuccessful_threshold[0]), exp_threshold_cmp);
            idx = (pm->distance > pm->unsuccessful_threshold_cnt) ?
                    pm->unsuccessful_threshold_cnt - 1 : (int)pm->distance - 1;
            pm->current_threshold.T1 = pm->unsuccessful_threshold[idx].T1;
            pm->current_threshold.T2 = pm->unsuccessful_threshold[idx].T2;
        } else {
            pm->current_threshold.T1 = 0;
            pm->current_threshold.T2 = 1;
        }    
    }
    pm->V_arrive = 0;
    pm->V_exe = 0;
    pm->VL_E = 0;
    pm->VL_G = 0;
    pm->unsuccessful_threshold_cnt = 0;
    pm->write_cnt = 0;
}

static void buddy_record_unsuccessful_threshold(struct plane_mananger *pm,
                                                double T1, double T2)
{
    int idx;

    if (pm->unsuccessful_threshold_cnt >= EXP_FAILED_MAX) {
        return;
    }

    idx = pm->unsuccessful_threshold_cnt++;
    pm->unsuccessful_threshold[idx].T1 = T1;
    pm->unsuccessful_threshold[idx].T2 = T2;
}

static bool buddy_exp_candidate_exists(struct plane_mananger *pm,
                                       struct line *line)
{
    struct expansion_candidate *cand;

    QTAILQ_FOREACH(cand, &pm->gc_buddy_block_list, entry) {
        if (cand->line == line) {
            return true;
        }
    }

    return false;
}

static struct line *buddy_get_expansion_buddy(struct ssd *ssd,
                                              struct line_mgmt *lm,
                                              struct line *victim)
{
    int parent_id, buddy_id;

    if (victim->line_size == ssd->sp.small_superblock_size) {
        parent_id = victim->id / 2;
        buddy_id = (parent_id * 2 == victim->id) ?
                   victim->id + 1 : victim->id - 1;
        if (buddy_id < 0 || buddy_id >= lm->tt_small_lines) {
            return NULL;
        }
        return &lm->small_lines[buddy_id];
    }

    if (victim->line_size == ssd->sp.medium_superblock_size) {
        parent_id = victim->id / 2;
        buddy_id = (parent_id * 2 == victim->id) ?
                   victim->id + 1 : victim->id - 1;
        if (buddy_id < 0 || buddy_id >= lm->tt_medium_lines) {
            return NULL;
        }
        return &lm->medium_lines[buddy_id];
    }

    return NULL;
}

static bool buddy_line_can_expansion_gc(struct line *line)
{
    return line &&
           (line->buddy_state == Buddy_Line_Victim ||
            line->buddy_state == Buddy_Line_Full);
}

static void buddy_try_enqueue_expansion_candidate(struct ssd *ssd,
                                                  struct ppa *ppa_for_gc,
                                                  struct line *victim)
{
    struct plane_mananger *pm;
    struct line_mgmt *lm;
    struct line *buddy;
    struct expansion_candidate *cand;
    double new_T1, new_T2;
    int pre_valid, extra_valid, expanded_valid;
    double t_p = 0;

    if (!ssd->sp.enable_expansion_gc) return;
    if (ssd->sp.baseline_large || ssd->sp.baseline_small) return;
    if (ssd->sp.enable_plan || ssd->sp.enable_plan_plus) return;
    if (victim->line_size == ssd->sp.large_superblock_size) return;

    pm = &ssd->pm[ppa_for_gc->g.ch][ppa_for_gc->g.lun];
    lm = &pm->lm;

    buddy = buddy_get_expansion_buddy(ssd, lm, victim);
    if (!buddy_line_can_expansion_gc(buddy)) return;
    if (buddy_exp_candidate_exists(pm, buddy)) return;

    pre_valid = victim->vpc;
    extra_valid = buddy->vpc;
    expanded_valid = pre_valid + extra_valid;
    t_p = ((double)ssd->sp.pg_rd_lat + (double)ssd->sp.pg_wr_lat) / 1000.0 *  expanded_valid;

    new_T1 = (pm->last_V_exe - pm->last_V_arrive)*t_p - extra_valid*(1+((double)ssd->sp.pg_wr_lat / ((double)ssd->sp.pg_rd_lat+1.0)));

    new_T2 = (double)extra_valid / (double)(pre_valid + 1);// add 1 to avoid divide-by-zero

    if (new_T1 >= pm->current_threshold.T1 &&
        new_T2 <= pm->current_threshold.T2) {
        cand = g_malloc0(sizeof(*cand));
        cand->line = buddy;
        QTAILQ_INSERT_TAIL(&pm->gc_buddy_block_list, cand, entry);
        pm->gc_buddy_block_cnt++;
       // pm->idle_trigger++;
        ftl_log("EXP_ENQUEUE ch=%d lun=%d line=%d size=%d "
                "T1=%.3f T2=%.3f curT1=%.3f curT2=%.3f cnt=%d\n",
                ppa_for_gc->g.ch, ppa_for_gc->g.lun,
                buddy->id, buddy->line_size,
                new_T1, new_T2,
                pm->current_threshold.T1, pm->current_threshold.T2,
                pm->gc_buddy_block_cnt);
    } else {
        buddy_record_unsuccessful_threshold(pm, new_T1, new_T2);
    }
}

static bool buddy_remove_expansion_line(struct ssd *ssd,
                                        struct line_mgmt *lm,
                                        struct line *line)
{
    if (line->line_size == ssd->sp.small_superblock_size) {
        if (line->buddy_state == Buddy_Line_Victim) {
            pqueue_remove(lm->victim_small_line_pq, line);
            lm->victim_small_line_cnt--;
        } else if (line->buddy_state == Buddy_Line_Full) {
            QTAILQ_REMOVE(&lm->full_small_line_list, line, entry);
            lm->full_small_line_cnt--;
        } else {
            return false;
        }
    } else if (line->line_size == ssd->sp.medium_superblock_size) {
        if (line->buddy_state == Buddy_Line_Victim) {
            pqueue_remove(lm->victim_medium_line_pq, line);
            lm->victim_medium_line_cnt--;
        } else if (line->buddy_state == Buddy_Line_Full) {
            QTAILQ_REMOVE(&lm->full_medium_line_list, line, entry);
            lm->full_medium_line_cnt--;
        } else {
            return false;
        }
    } else {
        return false;
    }

    line->pos = 0;
    return true;
}

static int buddy_ftl_pending_reqs(struct ssd *ssd)
{
    int pending = 0;

    if (!ssd->to_ftl || !ssd->n) {
        return 0;
    }

    for (int i = 1; i <= ssd->n->nr_pollers; i++) {
        if (ssd->to_ftl[i]) {
            pending += femu_ring_count(ssd->to_ftl[i]);
        }
    }

    return pending;
}

static bool buddy_pm_has_spare_service(struct plane_mananger *pm)
{
    if (pm->last_V_arrive <= 0 && pm->last_V_exe <= 0) {
        return true;
    }

    if (pm->last_V_arrive <= 0) {
        return true;
    }

    if (pm->last_V_exe <= 0) {
        return false;
    }

    return pm->last_V_exe >= pm->last_V_arrive * EXP_IDLE_TRAFFIC_MARGIN;
}

static bool buddy_pm_is_idle(struct ssd *ssd, int ch, int lun)
{
    uint64_t now;
    struct ssd_channel *chp;
    struct nand_lun *lunp;
    struct plane_mananger *pm;

    if (buddy_ftl_pending_reqs(ssd) > EXP_IDLE_PENDING_REQ_THRES) {
        return false;
    }

    now = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    chp = &ssd->ch[ch];
    lunp = &ssd->ch[ch].lun[lun];
    pm = &ssd->pm[ch][lun];

    if (chp->next_ch_avail_time > now) {
        return false;
    }

    if (lunp->next_lun_avail_time > now) {
        return false;
    }

    if (!buddy_pm_has_spare_service(pm)) {
        return false;
    }

    return true;
}
static int do_expansion_gc(struct ssd *ssd, struct ppa *ppa_for_gc)
{
    struct ppa ppa_list[100];
    struct nand_lun *lunp;
    int mp_size = 0;
    struct line *line = ppa_for_gc->lineptr;
    lunp = get_lun(ssd, ppa_for_gc);
    int moved_pages = 0;
    for (int pl = line->base_plane_id;
         pl < line->base_plane_id + line->line_size; pl++) {
        ppa_for_gc->g.pl = pl;
        moved_pages += clean_one_block_for_Buddy(ssd, ppa_for_gc, (line->vpc/ (ssd->sp.pgs_per_blk*line->line_size*1.0))> 0.1);
    }
    if (line->vpc == 0)
    {
        for (int pl = line->base_plane_id; pl < line->base_plane_id + line->line_size; pl++) 
        {
            ppa_for_gc->g.pl = pl;
            mark_block_free(ssd, ppa_for_gc);
            ppa_list[mp_size++] = *ppa_for_gc;
        }
        if (ssd->sp.enable_gc_delay) 
        {
            struct nand_cmd gce;
            gce.type = GC_IO;
            gce.cmd = NAND_ERASE;
            gce.stime = 0;
            ssd_advance_multiplane_status(ssd, ppa_list, mp_size, &gce);
            lunp->gc_endtime = lunp->next_lun_avail_time;
        }
    }  
    return moved_pages;
}

static int do_idle_expansion_gc_for_pm(struct ssd *ssd, int ch, int lun)
{
    struct plane_mananger *pm = &ssd->pm[ch][lun];
    struct line_mgmt *lm = &pm->lm;
    struct expansion_candidate *cand;
    struct line *line;
    struct ppa ppa = {0};
    int moved_pages;

    ftl_assert(ch >= 0 && ch < ssd->sp.nchs);
    ftl_assert(lun >= 0 && lun < ssd->sp.luns_per_ch);

    cand = QTAILQ_FIRST(&pm->gc_buddy_block_list);
    if (!cand) {
        return -1;
    }

    if (!buddy_pm_is_idle(ssd, ch, lun)) {
        pm->idle_trigger++;
        if ((pm->idle_trigger & 0x3ff) == 1) {
            ftl_log("EXP_IDLE_SKIP ch=%d lun=%d cand_cnt=%d pending=%d "
                    "last_arrive=%.6f last_exe=%.6f\n",
                    ch, lun, pm->gc_buddy_block_cnt,
                    buddy_ftl_pending_reqs(ssd),
                    pm->last_V_arrive, pm->last_V_exe);
        }
        return -1;
    }

    // if ( pm->Total_page_movements_for_gc > 0 &&
    //     pm->idle_page_move >= pm->Total_page_movements_for_gc / 10) {
    //     return -1;
    // }

    line = cand->line;
     
    if (!buddy_line_can_expansion_gc(line)) { // has done via normal GC
        ftl_log("EXP_DROP ch=%d lun=%d line=%d state=%d cand_cnt=%d\n",
                ch, lun, line ? line->id : -1,
                line ? line->buddy_state : -1,
                pm->gc_buddy_block_cnt);
        QTAILQ_REMOVE(&pm->gc_buddy_block_list, cand, entry);
        pm->gc_buddy_block_cnt--;
        g_free(cand);
        return -1;
    }
    ppa.g.ch = ch;
    ppa.g.lun = lun;
    ppa.g.blk = line->blk;
    ppa.lineptr = line;
    ftl_log("EXP_EXEC ch=%d lun=%d line=%d blk=%d size=%d vpc=%d "
            "cand_cnt=%d\n",
            ch, lun, line->id, line->blk, line->line_size, line->vpc,
            pm->gc_buddy_block_cnt);
    moved_pages = do_expansion_gc(ssd, &ppa);
    pm->idle_page_move += moved_pages;
    ftl_log("EXP_DONE ch=%d lun=%d line=%d blk=%d moved=%d remain_vpc=%d "
            "idle_moved=%"PRIu64" cand_cnt=%d\n",
            ch, lun, line->id, line->blk, moved_pages, line->vpc,
            pm->idle_page_move, pm->gc_buddy_block_cnt);
   // pm->V_exe += moved_pages;
    if (line->vpc == 0) 
    {
        if (!buddy_remove_expansion_line(ssd, lm, line))
        {
            QTAILQ_REMOVE(&pm->gc_buddy_block_list, cand, entry);
            pm->gc_buddy_block_cnt--;
            g_free(cand);
            return -1; 
        }
        QTAILQ_REMOVE(&pm->gc_buddy_block_list, cand, entry);
        pm->gc_buddy_block_cnt--;
        g_free(cand);
        mark_line_free_for_Buddy(ssd, &ppa);
    }
    return 0;
}

static int do_idle_expansion_gc_for_Buddy(struct ssd *ssd)
{
    for (int ch = 0; ch < ssd->sp.nchs; ch++) {
        for (int lun = 0; lun < ssd->sp.luns_per_ch; lun++) {
            if (do_idle_expansion_gc_for_pm(ssd, ch, lun) == 0) {
                return 0;
            }
        }
    }
    return -1;
}



static int do_gc(struct ssd *ssd, bool force)
{
    struct line *victim_line = NULL;
    struct ssdparams *spp = &ssd->sp;
    struct nand_lun *lunp;
    struct ppa ppa = {0};
    int ch, lun;

    victim_line = select_victim_line(ssd, force);
    if (!victim_line) {
        return -1;
    }

    ppa.g.blk = victim_line->id;
    ftl_debug("GC-ing line:%d,ipc=%d,victim=%d,full=%d,free=%d\n", ppa.g.blk,
              victim_line->ipc, ssd->lm.victim_line_cnt, ssd->lm.full_line_cnt,
              ssd->lm.free_line_cnt);

    /* copy back valid data */
    for (ch = 0; ch < spp->nchs; ch++) {
        for (lun = 0; lun < spp->luns_per_ch; lun++) {
            ppa.g.ch = ch;
            ppa.g.lun = lun;
            ppa.g.pl = 0;
            lunp = get_lun(ssd, &ppa);
            clean_one_block(ssd, &ppa);
            mark_block_free(ssd, &ppa);

            if (spp->enable_gc_delay) {
                struct nand_cmd gce;
                gce.type = GC_IO;
                gce.cmd = NAND_ERASE;
                gce.stime = 0;
                ssd_advance_status(ssd, &ppa, &gce);
            }

            lunp->gc_endtime = lunp->next_lun_avail_time;
        }
    }

    /* update line status */
    mark_line_free(ssd, &ppa);

    return 0;
}



static int do_gc_for_Buddy(struct ssd *ssd, struct ppa *ppa_for_gc, bool force)
{
    struct line *victim_line = NULL;
    struct ssdparams *spp = &ssd->sp;
    struct nand_lun *lunp;
    struct ppa ppa;
    struct ppa ppa_list[100];
    int mp_size = 0;
    victim_line = select_victim_line_for_Buddy(ssd, ppa_for_gc,force);
    if (!victim_line) {
        return -1;
    }
    struct plane_mananger *pm = &ssd->pm[ppa_for_gc->g.ch][ppa_for_gc->g.lun];
    int moved_pages = victim_line->vpc;
    if (ssd->sp.enable_expansion_gc) {
        buddy_try_enqueue_expansion_candidate(ssd, ppa_for_gc, victim_line);
    }

    ppa.g.blk = victim_line->blk; // in Buddy, line->id is the block number of the line
    ftl_debug("GC-ing line:%d,ipc=%d,victim=%d,full=%d,free=%d\n", ppa.g.blk,
              victim_line->ipc, ssd->lm.victim_line_cnt, ssd->lm.full_line_cnt,
              ssd->lm.free_line_cnt);
    ftl_log("BUDDY_GC ch=%d lun=%d blk=%d size=%d ipc=%d vpc=%d free_units=%d "
        "user_pages=%"PRIu64" gc_pages=%"PRIu64" allocL=%"PRIu64" allocM=%"PRIu64" allocS=%"PRIu64"\n",
        ppa_for_gc->g.ch, ppa_for_gc->g.lun,
        victim_line->blk, victim_line->line_size,
        victim_line->ipc, victim_line->vpc,
        buddy_free_units(&ssd->pm[ppa_for_gc->g.ch][ppa_for_gc->g.lun].lm),
        ssd->buddy_user_write_pages, ssd->buddy_gc_write_pages,
        ssd->buddy_alloc_large_lines, ssd->buddy_alloc_medium_lines,
        ssd->buddy_alloc_small_lines);
    ppa.g.ch = ppa_for_gc->g.ch;
    ppa.g.lun =  ppa_for_gc->g.lun;
    lunp = get_lun(ssd, &ppa);
    ppa.lineptr = victim_line; // in Buddy, we need to set the lineptr of the ppa to be GC-ed since we will directly

    for (int pl = victim_line->base_plane_id; pl < victim_line->base_plane_id + victim_line->line_size; pl++) {
        ppa.g.pl = pl;
        clean_one_block_for_Buddy(ssd, &ppa,false);
        mark_block_free(ssd, &ppa);
        ppa_list[mp_size++] = ppa;
    }

    if (spp->enable_gc_delay) 
    {
        struct nand_cmd gce;
        gce.type = GC_IO;
        gce.cmd = NAND_ERASE;
        gce.stime = 0;
        ssd_advance_multiplane_status(ssd, ppa_list, mp_size, &gce);
        lunp->gc_endtime = lunp->next_lun_avail_time;
    }

    mark_line_free_for_Buddy(ssd, &ppa);
    if (ssd->sp.enable_expansion_gc)
    {
       pm->Total_page_movements_for_gc += moved_pages;
       buddy_update_exp_threshold(pm);
    }
    return 0;
}

static uint64_t ssd_read(struct ssd *ssd, NvmeRequest *req)
{
    struct ssdparams *spp = &ssd->sp;
    uint64_t lba = req->slba;
    int nsecs = req->nlb;
    struct ppa ppa;
    uint64_t start_lpn = lba / spp->secs_per_pg;
    uint64_t end_lpn = (lba + nsecs - 1) / spp->secs_per_pg;
    uint64_t lpn;
    uint64_t sublat, maxlat = 0;
    struct ppa ppa_list[MAX_SUBREQ_NUM], mp_ppa_list[MAX_PLANE];
    bool addressed[MAX_SUBREQ_NUM] = {false};
    int current_ppa_idx = 0;

    if (end_lpn >= spp->tt_pgs) {
        ftl_err("start_lpn=%"PRIu64",tt_pgs=%d\n", start_lpn, ssd->sp.tt_pgs);
    }

    /* normal IO read path */

    if (ssd->sp.enable_Buddy)
    {
        for (lpn = start_lpn; lpn <= end_lpn; lpn++) 
        {
            ppa = get_maptbl_ent(ssd, lpn);
            if (!mapped_ppa(&ppa) || !valid_ppa(ssd, &ppa)) {
                //printf("%s,lpn(%" PRId64 ") not mapped to valid ppa\n", ssd->ssdname, lpn);
                //printf("Invalid ppa,ch:%d,lun:%d,blk:%d,pl:%d,pg:%d,sec:%d\n",
                //ppa.g.ch, ppa.g.lun, ppa.g.blk, ppa.g.pl, ppa.g.pg, ppa.g.sec);
                continue;
            }
            ssd->pm[ppa.g.ch][ppa.g.lun].V_arrive++;
            ppa_list[current_ppa_idx++] = ppa;
        }  
        int unaddress = current_ppa_idx;
        while (unaddress > 0)
        {
            int mp_size = 0;
            for (int i = 0 ; i < current_ppa_idx; i++)
            {
                if (addressed[i]) continue;
                if (mp_size == 0)
                {
                    mp_ppa_list[mp_size++] = ppa_list[i];
                    addressed[i] = true;
                    continue;
                }
                if (same_mp_key(&mp_ppa_list[0], &ppa_list[i])) 
                {
                    mp_ppa_list[mp_size++] = ppa_list[i];
                    addressed[i] = true;
                }
                if (mp_size == ssd->sp.pls_per_lun) break;
            }
            struct nand_cmd srd;
            srd.type = USER_IO;
            srd.cmd = NAND_READ;
            srd.stime = req->stime;
            sublat = ssd_advance_multiplane_status(ssd, mp_ppa_list, mp_size, &srd);
            if (ssd->sp.enable_expansion_gc && mp_size > 0)
            {
                struct plane_mananger *pm =
                    &ssd->pm[mp_ppa_list[0].g.ch][mp_ppa_list[0].g.lun];
                buddy_record_completion(pm, srd.stime + sublat, mp_size);
            }
            maxlat = (sublat > maxlat) ? sublat : maxlat;
            unaddress -= mp_size;
        }
    }
    else
    {
        for (lpn = start_lpn; lpn <= end_lpn; lpn++) 
        {
            ppa = get_maptbl_ent(ssd, lpn);
            if (!mapped_ppa(&ppa) || !valid_ppa(ssd, &ppa)) {
                //printf("%s,lpn(%" PRId64 ") not mapped to valid ppa\n", ssd->ssdname, lpn);
                //printf("Invalid ppa,ch:%d,lun:%d,blk:%d,pl:%d,pg:%d,sec:%d\n",
                //ppa.g.ch, ppa.g.lun, ppa.g.blk, ppa.g.pl, ppa.g.pg, ppa.g.sec);
                continue;
            }
            struct nand_cmd srd;
            srd.type = USER_IO;
            srd.cmd = NAND_READ;
            srd.stime = req->stime;
            sublat = ssd_advance_status(ssd, &ppa, &srd);
            maxlat = (sublat > maxlat) ? sublat : maxlat;
        }  
    }
    return maxlat;
}

static uint64_t ssd_write(struct ssd *ssd, NvmeRequest *req)
{
    uint64_t lba = req->slba;
    struct ssdparams *spp = &ssd->sp;
    int len = req->nlb;

    uint64_t start_lpn = lba /  ssd->sp.secs_per_pg;
    uint64_t end_lpn = (lba + len - 1) /  ssd->sp.secs_per_pg;
    struct ppa ppa;
    /* for potential future use for multiplane write */
    struct ppa ppa_list[MAX_SUBREQ_NUM], mp_ppa_list[MAX_PLANE];
    bool addressed[MAX_SUBREQ_NUM];
    int current_ppa_idx = 0;
    //
    uint64_t lpn;
    uint64_t curlat = 0, maxlat = 0;
    int size = (end_lpn - start_lpn + 1) ;
    int r;
    if (end_lpn >= spp->tt_pgs) {
        ftl_err("start_lpn=%"PRIu64",tt_pgs=%d\n", start_lpn, ssd->sp.tt_pgs);
    }

    if (ssd->sp.enable_Buddy)
    {
        while(should_gc_high_for_Buddy(ssd, &ppa))
        {
            /* perform GC here until !should_gc_for_Buddy(ssd) */
            r = do_gc_for_Buddy(ssd, &ppa,true);
            if (r == -1)
                break;
        }
    }
    else 
    {
        while (should_gc_high(ssd)) {
        /* perform GC here until !should_gc(ssd) */
        r = do_gc(ssd, true);
        if (r == -1)
            break;
         }
    }

    if (spp->enable_Buddy)
    {
        int req_pages_per_pm;
        int stripe_width = spp->nchs * spp->luns_per_ch;

        /*
         * get_new_page_for_Buddy stripes consecutive LPNs by channel/lun:
         *   ch  = lpn % nchs
         *   lun = lpn / nchs % luns_per_ch
         * Therefore the superblock size selected for one host request should
         * be based on how many pages each plane manager receives, not on the
         * total request page count across all channels.
         */
        if (stripe_width <= 0) {
            stripe_width = 1;
        }
        req_pages_per_pm = (size + stripe_width - 1) / stripe_width;

        if (req_pages_per_pm >= spp->large_superblock_size) size = spp->large_superblock_size;
        else if (req_pages_per_pm >= spp->medium_superblock_size) size = spp->medium_superblock_size;
        else size = spp->small_superblock_size;

        if (ssd->sp.baseline_large || ssd->sp.enbale_copyback)
        {
            size = ssd->sp.large_superblock_size;
        } 
        else if (ssd->sp.baseline_small)
        {
            size = ssd->sp.small_superblock_size;
        }
        else if (ssd->sp.enable_plan || ssd->sp.enable_plan_plus)// plan and plan+ support large and medium superblocks
        {
           if (size == spp->medium_superblock_size) size = spp->small_superblock_size;
        }

        uint64_t req_write_pages = end_lpn - start_lpn + 1;
        uint64_t page_bytes = (uint64_t)spp->secs_per_pg * spp->secsz;
        ssd->buddy_user_write_pages += req_write_pages;
        if (ssd->buddy_next_user_log_pages == 0) {
            ssd->buddy_next_user_log_pages = 8192;
        }
        if (ssd->buddy_user_write_pages >= ssd->buddy_next_user_log_pages) {
            while (ssd->buddy_next_user_log_pages <= ssd->buddy_user_write_pages) {
                ssd->buddy_next_user_log_pages += 8192;
            }
            ftl_log("BUDDY_USER_WRITE total_pages=%"PRIu64" total_MiB=%"PRIu64" "
                    "req_pages=%"PRIu64" slba=%"PRIu64" nlb=%d chosen_size=%d "
                    "allocL=%"PRIu64" allocM=%"PRIu64" allocS=%"PRIu64"\n",
                    ssd->buddy_user_write_pages,
                    ssd->buddy_user_write_pages * page_bytes / 1024 / 1024,
                    req_write_pages, lba, len, size,
                    ssd->buddy_alloc_large_lines,
                    ssd->buddy_alloc_medium_lines,
                    ssd->buddy_alloc_small_lines);
        }


        for (lpn = start_lpn; lpn <= end_lpn; lpn++)
        {
            
            ppa = get_maptbl_ent(ssd, lpn);
            if (mapped_ppa(&ppa))
            {
                /* update old page information first */
                if (ssd->sp.enbale_copyback)
                {
                    cb_mark_subpage_invalid(ssd, &ppa);
                } 
                else 
                {
                    mark_page_invalid(ssd, &ppa);
                    set_rmap_ent(ssd, INVALID_LPN, &ppa);
                }
            }
            ppa = get_new_page_for_Buddy(ssd, lpn, size);

            if (ssd->sp.enbale_copyback) 
            {
                int8_t old_mask = get_lpn_mask(ssd, lpn);
                uint8_t new_mask = cb_get_lpn_write_mask(ssd, lpn, lba, len);// check partial page write and set mask accordingly
                ftl_assert(new_mask != 0);
                set_lpn_mask(ssd, lpn, old_mask | new_mask);
            }
            ssd->pm[ppa.g.ch][ppa.g.lun].write_cnt++;
            ssd->pm[ppa.g.ch][ppa.g.lun].V_arrive+=(ssd->sp.pg_wr_lat/(ssd->sp.pg_rd_lat+1.0));

          

            set_maptbl_ent(ssd, lpn, &ppa);
            /* update rmap */
            set_rmap_ent(ssd, lpn, &ppa);
            mark_page_valid(ssd, &ppa);
            ssd_advance_write_pointer_for_Buddy(ssd, ppa, ppa.lineptr->line_size);
            addressed[current_ppa_idx] = false;
            ppa_list[current_ppa_idx++] = ppa;
        }
        ftl_assert(current_ppa_idx == (end_lpn - start_lpn + 1));
        int unaddress = current_ppa_idx;
        while (unaddress > 0)
        {
            int mp_size = 0;
            for (int i = 0 ; i < current_ppa_idx; i++)
            {
                if (addressed[i]) continue;
                if (mp_size == 0)
                {
                    mp_ppa_list[mp_size++] = ppa_list[i];
                    addressed[i] = true;
                    continue;
                }
                if (same_mp_key(&mp_ppa_list[0], &ppa_list[i])) 
                {
                    mp_ppa_list[mp_size++] = ppa_list[i];
                    addressed[i] = true;
                }
                if (mp_size == spp->pls_per_lun) break;
            }
            struct nand_cmd swr;
            swr.type = USER_IO;
            swr.cmd = NAND_WRITE;
            swr.stime = req->stime;
            curlat = ssd_advance_multiplane_status(ssd, mp_ppa_list, mp_size, &swr);
            if (ssd->sp.enable_expansion_gc && mp_size > 0)
            {
                struct plane_mananger *pm =
                    &ssd->pm[mp_ppa_list[0].g.ch][mp_ppa_list[0].g.lun];
                buddy_record_completion(pm, swr.stime + curlat, mp_size*(ssd->sp.pg_wr_lat/(ssd->sp.pg_rd_lat+1.0)));
                buddy_update_exp_threshold(pm);
            }
            
            maxlat = (curlat > maxlat) ? curlat : maxlat;
            unaddress -= mp_size;
        }
    }
    else
    {
        for (lpn = start_lpn; lpn <= end_lpn; lpn++)
        {
            ppa = get_maptbl_ent(ssd, lpn);
            if (mapped_ppa(&ppa))
            {
                /* update old page information first */
                mark_page_invalid(ssd, &ppa);
                set_rmap_ent(ssd, INVALID_LPN, &ppa);
            }
        /* new write */
            ppa = get_new_page(ssd);
        /* update maptbl */
            set_maptbl_ent(ssd, lpn, &ppa);
            /* update rmap */
            set_rmap_ent(ssd, lpn, &ppa);
            mark_page_valid(ssd, &ppa);
        /* need to advance the write pointer here */
            ssd_advance_write_pointer(ssd);
        //ssd_advance_write_pointer(ssd);
            struct nand_cmd swr;
            swr.type = USER_IO;
            swr.cmd = NAND_WRITE;
            swr.stime = req->stime;
            /* get latency statistics */
            curlat = ssd_advance_status(ssd, &ppa, &swr);
            maxlat = (curlat > maxlat) ? curlat : maxlat;
         }
    }
    return maxlat;
}

static uint64_t ssd_trim(struct ssd *ssd, NvmeRequest *req)
{
    struct ssdparams *spp = &ssd->sp;
    NvmeDsmRange *ranges = req->dsm_ranges;
    int nr_ranges = req->dsm_nr_ranges;
    // uint32_t attributes = req->dsm_attributes;
    
    int total_trimmed_pages = 0;
    int total_already_invalid = 0;
    int total_out_of_bounds = 0;
    
    if (!ranges || nr_ranges <= 0) {
        printf("TRIM: Invalid ranges or count\n");
        return 0;
    }
    
    // printf("TRIM: Processing %d ranges (attributes=0x%x)\n", nr_ranges, attributes);
    
    for (int range_idx = 0; range_idx < nr_ranges; range_idx++) {
        uint64_t slba = le64_to_cpu(ranges[range_idx].slba);
        uint32_t nlb = le32_to_cpu(ranges[range_idx].nlb);
        // uint32_t cattr = le32_to_cpu(ranges[range_idx].cattr);
        
        uint64_t start_lpn = slba / spp->secs_per_pg;
        uint64_t end_lpn = (slba + nlb - 1) / spp->secs_per_pg;
        uint64_t lpn;
        struct ppa ppa;
        int trimmed_pages = 0;
        int already_invalid = 0;

        // ftl_debug("TRIM Range %d: LBA %lu + %u sectors, LPN range %lu-%lu (%lu pages), cattr=0x%x\n", 
        //        range_idx, slba, nlb, start_lpn, end_lpn, end_lpn - start_lpn + 1, cattr);

        // Boundary check
        if (end_lpn >= spp->tt_pgs) {
            ftl_err("TRIM: Range %d exceeds FTL capacity - end_lpn=%lu, tt_pgs=%d\n", 
                   range_idx, end_lpn, spp->tt_pgs);
            total_out_of_bounds++;
            continue;  // Skip this range, continue with others
        }

        // Process each LPN in this range
        for (lpn = start_lpn; lpn <= end_lpn; lpn++) {
            ppa = get_maptbl_ent(ssd, lpn);
            
            // Skip already unmapped/invalid pages
            if (!mapped_ppa(&ppa) || !valid_ppa(ssd, &ppa)) {
                already_invalid++;
                continue;
            }

            // Invalidate the existing mapped page
            mark_page_invalid(ssd, &ppa);
            
            // Clear reverse mapping
            set_rmap_ent(ssd, INVALID_LPN, &ppa);
            
            // Set mapping table entry as unmapped
            ppa.ppa = UNMAPPED_PPA;
            set_maptbl_ent(ssd, lpn, &ppa);
            
            trimmed_pages++;
        }
        
        total_trimmed_pages += trimmed_pages;
        total_already_invalid += already_invalid;
        
        // ftl_debug("TRIM Range %d: %d pages trimmed, %d already invalid\n", 
        //        range_idx, trimmed_pages, already_invalid);
    }

    if (ssd->sp.enable_Buddy && total_trimmed_pages > 0) {
        ftl_log("BUDDY_TRIM ranges=%d trimmed_pages=%d already_invalid=%d out_of_bounds=%d\n",
                nr_ranges, total_trimmed_pages, total_already_invalid,
                total_out_of_bounds);
    }

    // Free the ranges array
    g_free(ranges);
    req->dsm_ranges = NULL;
    req->dsm_nr_ranges = 0;
    req->dsm_attributes = 0;

    return 0;  // Assume TRIM operations have no NAND latency
}

/* ========== FDP FTL Implementation ========== */

/*
 * get_next_free_ru - dequeue a free RU from a reclaim group
 */
static FemuReclaimUnit *get_next_free_ru(struct ssd *ssd,
                                         FemuReclaimGroup *rg)
{
    struct ru_mgmt *rm = rg->ru_mgmt;
    FemuReclaimUnit *ru;

    ru = QTAILQ_FIRST(&rm->free_ru_list);
    if (!ru) {
        ftl_err("No free RUs left in rg[%d]\n", rg->rgidx);
        return NULL;
    }

    QTAILQ_REMOVE(&rm->free_ru_list, ru, entry);
    rm->free_ru_cnt--;
    return ru;
}

static void fdp_log_ru_transition(struct ssd *ssd, uint16_t rgid,
                                  FemuRuHandle *ruh, FemuReclaimUnit *ru,
                                  const char *tag)
{
    struct ru_mgmt *rm;
    int ruhid = -1;

    if (!ssd || rgid >= ssd->nrg || !ssd->rg[rgid].ru_mgmt) {
        ftl_log("FDP[%s] invalid rgid=%u\n", tag, rgid);
        return;
    }

    rm = ssd->rg[rgid].ru_mgmt;
    ftl_log("FDP[%s] rg=%u free=%lu victim=%d full=%d thres=%lu high=%lu tt=%lu\n",
            tag, rgid, rm->free_ru_cnt, rm->victim_ru_cnt, rm->full_ru_cnt,
            rm->gc_thres_rus, rm->gc_thres_rus_high, rm->tt_rus);

    if (ruh) {
        ruhid = ruh->ruhid;
        ftl_log("FDP[%s] ruh=%d curr_ru=%d ru=%d next_line=%d/%d vpc=%d ipc=%d in_use=%d live_pages=%d curr_rg=%u hbmw=%lu mbmw=%lu mbe=%lu\n",
                tag, ruhid, ruh->curr_ru ? ruh->curr_ru->ruidx : -1,
                ru ? ru->ruidx : -1,
                ru ? ru->next_line_index : -1,
                ru ? ru->n_lines : -1,
                ru ? ru->vpc : -1,
                ru ? ru->ipc : -1,
                ruh->ru_in_use_cnt, ruh->ruh_live_pages_cnt, ruh->curr_rg,
                ruh->hbmw, ruh->mbmw, ruh->mbe);
    }
}

/*
 * fdp_set_ru_write_pointer - reset RU write pointer to first line
 */
static void fdp_set_ru_write_pointer(struct ssd *ssd, FemuReclaimUnit *ru)
{
    struct write_pointer *wptr = ru->ssd_wptr;

    ftl_assert(wptr != NULL);
    wptr->curline = ru->lines[0];
    wptr->ch = 0;
    wptr->lun = 0;
    wptr->pg = 0;
    wptr->blk = wptr->curline->id;
    wptr->pl = 0;
}

/*
 * fdp_get_new_ru - allocate a fresh free RU for a given RUH
 */
static FemuReclaimUnit *fdp_get_new_ru(struct ssd *ssd, uint16_t rgidx,
                                       uint16_t ruhid)
{
    FemuRuHandle *eruh = &ssd->ruhs[ruhid];
    FemuReclaimGroup *rg = &ssd->rg[rgidx];
    FemuReclaimUnit *new_ru;

    new_ru = get_next_free_ru(ssd, rg);
    if (!new_ru) {
        ftl_err("No reclaim unit available for ruh %d\n", ruhid);
        fdp_log_ru_transition(ssd, rgidx, &ssd->ruhs[ruhid], NULL,
                              "ALLOC_RU_FAIL");
        return NULL;
    }
    new_ru->rgidx = rgidx;
    new_ru->ruh = eruh;
    new_ru->last_init_time = qemu_clock_get_us(QEMU_CLOCK_REALTIME);
    new_ru->last_invalidated_time = 0;
    new_ru->erase_cnt = 0;
    new_ru->my_cb = 0.0f;
    new_ru->chance_token = 0;

    fdp_set_ru_write_pointer(ssd, new_ru);
    eruh->ru_in_use_cnt++;

    /* update NvmeRuHandle to reflect the new active RU's ruamw */
    if (eruh->ruh && eruh->ruh->rus) {
        eruh->ruh->rus[rgidx] = new_ru->nvme_ru;
    }

    ftl_assert(new_ru->ruh == eruh);
    return new_ru;
}

/*
 * fdp_get_new_page - get next PPA from an RU's write pointer
 */
static struct ppa fdp_get_new_page(struct ssd *ssd, FemuReclaimUnit *ru)
{
    struct write_pointer *wpp = ru->ssd_wptr;
    struct ppa ppa;

    ftl_assert(ru != NULL);
    ftl_assert(wpp != NULL);

    ppa.ppa = 0;
    ppa.g.ch = wpp->ch;
    ppa.g.lun = wpp->lun;
    ppa.g.pg = wpp->pg;
    ppa.g.blk = wpp->blk;
    ppa.g.pl = wpp->pl;
    ftl_assert(ppa.g.pl == 0);

    return ppa;
}

/*
 * fdp_advance_ru_pointer - advance RU write pointer. When RU fills up,
 * move it to victim/full list and allocate a new RU for the RUH.
 * Returns the (possibly new) current RU.
 */
static FemuReclaimUnit *fdp_advance_ru_pointer(struct ssd *ssd,
                                               FemuReclaimGroup *rg,
                                               FemuRuHandle *ruh,
                                               FemuReclaimUnit *ru, bool from_gc)
{
    struct ssdparams *spp = &ssd->sp;
    struct ru_mgmt *rm = rg->ru_mgmt;
    struct write_pointer *wpp = ru->ssd_wptr;
    FemuReclaimUnit *new_ru = NULL;
    bool is_full = true;
    bool ru_exhausted = false; /* set when we cross the RU boundary */

    check_addr(wpp->ch, spp->nchs);
    wpp->ch++;
    if (wpp->ch == spp->nchs) {
        wpp->ch = 0;
        check_addr(wpp->lun, spp->luns_per_ch);
        wpp->lun++;
        if (wpp->lun == spp->luns_per_ch) {
            wpp->lun = 0;
            check_addr(wpp->pg, spp->pgs_per_blk);
            wpp->pg++;
            if (wpp->pg == spp->pgs_per_blk) {
                wpp->pg = 0;
                ru_exhausted = true;
                fdp_log_ru_transition(ssd, rg->rgidx, ruh, ru,
                                      "RU_ADV_EXHAUST_BEFORE_CLASSIFY");
                /* RU's line(s) are fully written - classify it */
                for (int i = 0; i < ru->n_lines; i++) {
                    struct line *line = ru->lines[i];
                    if (line->vpc != spp->pgs_per_line) {
                        is_full = false;
                    }
                }

                /* update RU vpc from its lines */
                ru->vpc = 0;
                for (int i = 0; i < ru->n_lines; i++) {
                    ru->vpc += ru->lines[i]->vpc;
                }

                if (is_full) {
                    QTAILQ_INSERT_TAIL(&rm->full_ru_list, ru, entry);
                    rm->full_ru_cnt++;
                    fdp_log_ru_transition(ssd, rg->rgidx, ruh, ru,
                                          "RU_ADV_TO_FULL");
                } else {
                    ru->utilization = (float)ru->vpc / ru->npages;
                    pqueue_insert(rm->victim_ru_pq, ru);
                    rm->victim_ru_cnt++;
                    fdp_log_ru_transition(ssd, rg->rgidx, ruh, ru,
                                          "RU_ADV_TO_VICTIM");
                }
                // if (ruh && ruh->curr_ru == ru) {
                //  ruh->curr_ru = NULL;
                // }

                /* allocate a new RU for this RUH */
                if (ruh != NULL) {
                    check_addr(wpp->blk, spp->blks_per_pl);
                    // if (!from_gc) 
                    // {
                    //     fdp_log_ru_transition(ssd, rg->rgidx, ruh, ru,
                    //                             "RU_ADV_ALLOC_NEW_BEFORE_GC");
                    //     do_gc_fdp_style(ssd, ru->rgidx, ruh->ruhid, true);
                    //     fdp_log_ru_transition(ssd, rg->rgidx, ruh, ru,
                    //                             "RU_ADV_ALLOC_NEW_AFTER_GC");
                    // }
                    // if (ruh->ruh_type == NVME_RUHT_PERSISTENTLY_ISOLATED &&
                    // ruh->curr_ru && ruh->curr_ru != ru) 
                    // {
                    //     new_ru = ruh->curr_ru;
                    // }
                    // else
                    // {
                         new_ru = fdp_get_new_ru(ssd, ru->rgidx, ruh->ruhid);
                        if (!new_ru) {
                            ftl_err("No free RU for ruh %d: device full\n",
                                    ruh->ruhid);
                            /*
                                * Signal device pressure: clear curr_ru so
                                * callers know no active write frontier exists.
                                */
                            ruh->curr_ru = NULL;
                            fdp_log_ru_transition(ssd, rg->rgidx, ruh, ru,
                                                    "RU_ADV_ALLOC_NEW_FAIL");
                            return NULL;
                        }
                   // }
           
                   
                    ftl_log("FDP[RU_ADV_ALLOC_NEW_OK] rg=%u ruh=%u old_ru=%u new_ru=%u free=%lu victim=%d full=%d\n",
                            rg->rgidx, ruh->ruhid, ru->ruidx, new_ru->ruidx,
                            rm->free_ru_cnt, rm->victim_ru_cnt,
                            rm->full_ru_cnt);
                    FDP_TRACE(ssd, "RU_ROTATE ruhid=%u old_ru=%u "
                              "new_ru=%u reason=full\n",
                              ruh->ruhid, ru->ruidx, new_ru->ruidx);
                    wpp = new_ru->ssd_wptr;
                    wpp->blk = wpp->curline->id;
                    check_addr(wpp->blk, spp->blks_per_pl);
                    ftl_assert(wpp->pg == 0);
                    ftl_assert(wpp->lun == 0);
                    ftl_assert(wpp->ch == 0);
                    ftl_assert(wpp->pl == 0);
                }
            }
        }
    }

    /*
     * Return value semantics:
     *   new_ru non-NULL  → RU boundary crossed, new RU allocated
     *   NULL             → RU exhausted but no free RU (device full)
     *   ru               → mid-RU, no boundary crossed yet
     *
     * We use ru_exhausted to distinguish the "device full" NULL from
     * the "mid-RU, returning same ru" case.
     */
    if (new_ru) {
        return new_ru;
    }
    if (ru_exhausted) {
        /* RU is now in full_ru_list/victim_pq; signal caller via NULL */
        fdp_log_ru_transition(ssd, rg->rgidx, ruh, ru,
                              "RU_ADV_EXHAUST_RETURN_NULL");
        return NULL;
    }
    return ru;
}

/*
 * mark_page_valid_fdp - mark page valid and update RU/line statistics
 */
static void mark_page_valid_fdp(struct ssd *ssd, struct ppa *ppa,
                                FemuReclaimUnit *ru)
{
    struct nand_block *blk = NULL;
    struct nand_page *pg = NULL;
    struct line *line;

    pg = get_pg(ssd, ppa);
    ftl_assert(pg->status == PG_FREE);
    pg->status = PG_VALID;

    blk = get_blk(ssd, ppa);
    ftl_assert(blk->vpc >= 0 && blk->vpc < ssd->sp.pgs_per_blk);
    blk->vpc++;

    line = get_line(ssd, ppa);
    ftl_assert(line->vpc >= 0 && line->vpc < ssd->sp.pgs_per_line);
    line->vpc++;

    /* update RU vpc from its line (single-line RU fast path) */
    ftl_assert(line->my_ru == ru);
    if (ru->n_lines == 1) {
        ru->vpc = line->vpc;
    } else {
        ru->vpc = 0;
        for (int i = 0; i < ru->n_lines; i++) {
            ru->vpc += ru->lines[i]->vpc;
        }
    }

    ru->ruh->ruh_live_pages_cnt++;
}

/*
 * mark_page_invalid_fdp - invalidate a page and update RU/line/victim state
 */
static void mark_page_invalid_fdp(struct ssd *ssd, struct ppa *ppa)
{
    struct ssdparams *spp = &ssd->sp;
    struct nand_block *blk = NULL;
    struct nand_page *pg = NULL;
    struct line *line;
    FemuReclaimUnit *ru;
    struct ru_mgmt *rm;
    bool was_full_ru = false;

    pg = get_pg(ssd, ppa);
    if (pg->status == PG_INVALID) {
        return;  /* already invalidated */
    }
    ftl_assert(pg->status == PG_VALID);
    pg->status = PG_INVALID;

    blk = get_blk(ssd, ppa);
    ftl_assert(blk->ipc >= 0 && blk->ipc < spp->pgs_per_blk);
    blk->ipc++;
    ftl_assert(blk->vpc > 0 && blk->vpc <= spp->pgs_per_blk);
    blk->vpc--;

    line = get_line(ssd, ppa);
    ftl_assert(line->ipc >= 0 && line->ipc < spp->pgs_per_line);
    if (line->vpc == spp->pgs_per_line) {
        ftl_assert(line->ipc == 0);
    }
    line->ipc++;
    ftl_assert(line->vpc > 0 && line->vpc <= spp->pgs_per_line);
    line->vpc--;

    /* update RU state */
    ru = line->my_ru;
    ftl_assert(ru != NULL);
    rm = ssd->rg[ru->rgidx].ru_mgmt;
    /* aggregate ipc across all lines in this RU (n_lines=1 in typical config) */
    ru->ipc = 0;
    for (int li = 0; li < ru->n_lines; li++) {
        ru->ipc += ru->lines[li]->ipc;
    }

    FDP_TRACE(ssd, "INVAL ppa(ch=%u/lun=%u/blk=%u/pg=%u) "
              "ru=%u vpc=%d->%d was_full=%d\n",
              (unsigned)ppa->g.ch, (unsigned)ppa->g.lun,
              (unsigned)ppa->g.blk, (unsigned)ppa->g.pg,
              ru->ruidx, ru->vpc, ru->vpc - 1,
              (ru->vpc == spp->pgs_per_line * ru->n_lines));

    /* check if RU was full and needs to move to victim */
    if (ru->vpc + 1 == spp->pgs_per_line * ru->n_lines) {
        was_full_ru = true;
    }

    /* update RU vpc and victim queue priority based on GC strategy */
    ru->vpc--;
    ru->utilization = (ru->vpc + ru->ipc > 0) ?
        (float)ru->vpc / (ru->vpc + ru->ipc) : 0.0f;
    ru->last_invalidated_time = qemu_clock_get_us(QEMU_CLOCK_REALTIME);

    switch (rm->mgmt_type) {
    case GC_GLOBAL_GREEDY:
    case GC_GLOBAL_RAND:
    case GC_NOISY_RUH_CUSTOM:
        if (ru->pos) {
            pqueue_change_priority(rm->victim_ru_pq, ru->vpc, ru);
        }
        if (was_full_ru) {
            QTAILQ_REMOVE(&rm->full_ru_list, ru, entry);
            rm->full_ru_cnt--;
            pqueue_insert(rm->victim_ru_pq, ru);
            rm->victim_ru_cnt++;
            /* also insert into per-RUH queue if applicable */
            if (ru->ruh && ru->ruh->ru_mgmt) {
                pqueue_insert(ru->ruh->ru_mgmt->victim_ru_pq, ru);
                ru->ruh->ru_mgmt->victim_ru_cnt++;
            }
        }
        break;

    case GC_GLOBAL_CB:
        if (ru->utilization < 1.0f && ru->last_invalidated_time > 0) {
            ru->my_cb = (uint64_t)(100000.0f * ru->utilization /
                ((1.0f - ru->utilization + 0.001f) *
                 (float)ru->last_invalidated_time));
        }
        if (ru->pos) {
            pqueue_change_priority(rm->victim_ru_cb, (pqueue_pri_t)ru->my_cb,
                                   ru);
            pqueue_change_priority(rm->victim_ru_pq, ru->vpc, ru);
        }
        if (was_full_ru) {
            QTAILQ_REMOVE(&rm->full_ru_list, ru, entry);
            rm->full_ru_cnt--;
            pqueue_insert(rm->victim_ru_cb, ru);
            pqueue_insert(rm->victim_ru_pq, ru);
            rm->victim_ru_cnt++;
        }
        break;

    default:
        if (ru->pos) {
            pqueue_change_priority(rm->victim_ru_pq, ru->vpc, ru);
        }
        if (was_full_ru) {
            QTAILQ_REMOVE(&rm->full_ru_list, ru, entry);
            rm->full_ru_cnt--;
            pqueue_insert(rm->victim_ru_pq, ru);
            rm->victim_ru_cnt++;
        }
        break;
    }
}

/*
 * select_victim_ru_from_ruh - pick victim from a specific RUH's queue
 */
static FemuReclaimUnit *select_victim_ru_from_ruh(struct ssd *ssd,
                                                   uint16_t rgid,
                                                   uint16_t ruhid)
{
    FemuReclaimUnit *victim_ru = NULL;
    struct ru_mgmt *ru_mgmt = ssd->ruhs[ruhid].ru_mgmt;

    if (!ru_mgmt) {
        return NULL;
    }

    victim_ru = pqueue_pop(ru_mgmt->victim_ru_pq);
    if (victim_ru) {
        ru_mgmt->victim_ru_cnt--;
    }
    return victim_ru;
}

/*
 * select_victim_ru - pick best victim RU based on configured GC strategy
 */
static FemuReclaimUnit *select_victim_ru(struct ssd *ssd, uint16_t rgid,
                                         uint16_t ruhid, bool force)
{
    struct ru_mgmt *rm = ssd->rg[rgid].ru_mgmt;
    FemuReclaimUnit *victim_ru = NULL;

    switch (rm->mgmt_type) {
    case GC_GLOBAL_GREEDY:
        victim_ru = pqueue_pop(rm->victim_ru_pq);
        break;

    case GC_GLOBAL_CB:
        victim_ru = pqueue_pop(rm->victim_ru_cb);
        break;

    case GC_GLOBAL_RAND:
        victim_ru = pqueue_randpop(rm->victim_ru_pq);
        break;

    case GC_NOISY_RUH_CUSTOM: {
        /*
         * Cross-RUH selection: find lowest vpc across all RUHs
         * that exceed their custom GC threshold.
         */
        FemuReclaimUnit *ru = NULL;
        int best_ruh = -1;
        int i;
        for (i = 0; i < (int)ssd->nruhs; i++) {
            if (!ssd->ruhs[i].ru_mgmt) {
                continue;
            }
            if (ssd->ruhs[i].ru_in_use_cnt <=
                ssd->ruhs[i].ru_mgmt->custom_gc_threshold) {
                continue;
            }
            ru = pqueue_peek(ssd->ruhs[i].ru_mgmt->victim_ru_pq);
            if (!ru) {
                continue;
            }
            if (!victim_ru || ru->vpc < victim_ru->vpc) {
                best_ruh = i;
                victim_ru = ru;
            }
        }
        if (best_ruh >= 0) {
            victim_ru = pqueue_pop(
                ssd->ruhs[best_ruh].ru_mgmt->victim_ru_pq);
            if (victim_ru) {
                ssd->ruhs[best_ruh].ru_mgmt->victim_ru_cnt--;
                /* also remove from global queue */
                pqueue_remove(rm->victim_ru_pq, victim_ru);
            }
        } else {
            /* fallback to global greedy */
            victim_ru = pqueue_pop(rm->victim_ru_pq);
        }
        break;
    }

    case GC_SELECTIVE_RUH:
    case GC_EXPLOIT_SEQUENTIAL:
        victim_ru = pqueue_pop(rm->victim_ru_pq);
        break;

    case GC_SELECTIVE_RUH_SOCIAL_WELFARE:
        victim_ru = select_victim_ru_from_ruh(ssd, rgid, ruhid);
        break;

    case GC_BIT_POPULATION:
    case GC_GLOBAL_WARM:
    case GC_SELECTIVE_RUH_ADV:
    case GC_SELECTIVE_MIDAS_OP:
    default:
        /* fallback to greedy */
        victim_ru = pqueue_pop(rm->victim_ru_pq);
        break;
    }

    if (!victim_ru) {
        /*
         * victim_ru_pq is empty: all in-use RUs are still fully written
         * with no invalidations yet (e.g., during sequential fill).
         * Fall back to full_ru_list: pick any fully-written RU that is
         * not the current active RU for any RUH.  Migrating all-valid
         * pages is expensive (high WAF) but avoids abort/crash when the
         * device is under extreme write pressure.
         */
        FemuReclaimUnit *cand;
        QTAILQ_FOREACH(cand, &rm->full_ru_list, entry) {
            bool is_active = false;
            for (uint16_t ri = 0; ri < (uint16_t)ssd->nruhs; ri++) {
                if (ssd->ruhs[ri].curr_ru == cand ||
                    ssd->ruhs[ri].gc_ru == cand) {
                    is_active = true;
                    break;
                }
            }
            if (!is_active) {
                victim_ru = cand;
                QTAILQ_REMOVE(&rm->full_ru_list, cand, entry);
                rm->full_ru_cnt--;
                break;
            }
        }
        if (!victim_ru) {
            fdp_log_ru_transition(ssd, rgid,
                                  ((uint16_t)ruhid < ssd->nruhs) ?
                                  &ssd->ruhs[ruhid] : NULL,
                                  NULL, "GC_NO_VICTIM");
            return NULL;
        }
        /* victim came from full_ru_list; pos==0, vpc already set */
        return victim_ru;
    }

    if (!force && victim_ru->vpc > 0) {
        int threshold = ssd->sp.pgs_per_line / 8;
        if (victim_ru->ipc < threshold) {
            /* put it back */
            pqueue_insert(rm->victim_ru_pq, victim_ru);
            return NULL;
        }
    }

    victim_ru->pos = 0;
    rm->victim_ru_cnt--;

    return victim_ru;
}

/*
 * gc_write_page_fdp_style - relocate a valid page to a GC destination RU
 */
static FemuReclaimUnit* gc_write_page_fdp_style(struct ssd *ssd, struct ppa *old_ppa,
                                    FemuReclaimUnit *new_ru)
{
    struct ppa new_ppa;
    struct nand_lun *new_lun;
    uint64_t lpn = get_rmap_ent(ssd, old_ppa);
    FemuReclaimUnit *ret_ru;

    ftl_assert(valid_lpn(ssd, lpn));

    new_ppa = fdp_get_new_page(ssd, new_ru);
    set_maptbl_ent(ssd, lpn, &new_ppa);
    set_rmap_ent(ssd, lpn, &new_ppa);
    mark_page_valid_fdp(ssd, &new_ppa, new_ru);

    FDP_TRACE(ssd, "GC_MIGRATE lpn=%lu src(ch=%u/lun=%u/blk=%u/pg=%u) "
              "dst(ch=%u/lun=%u/blk=%u/pg=%u) dest_ruhid=%u\n",
              lpn, (unsigned)old_ppa->g.ch, (unsigned)old_ppa->g.lun,
              (unsigned)old_ppa->g.blk, (unsigned)old_ppa->g.pg,
              (unsigned)new_ppa.g.ch, (unsigned)new_ppa.g.lun,
              (unsigned)new_ppa.g.blk, (unsigned)new_ppa.g.pg,
              new_ru->ruh->ruhid);

    /* advance GC RU's write pointer; update dest RUH's curr_ru */
    ret_ru = fdp_advance_ru_pointer(ssd, &ssd->rg[new_ru->rgidx],
                                    new_ru->ruh, new_ru, 1);
    
    if (!ret_ru)   
    {
         ftl_err("gc_write_page_fdp_style: GC dest RU exhausted and no replacement RU\n");
         return NULL;
    }         
                                    
    if (ret_ru && ret_ru != new_ru->ruh->curr_ru) {
        new_ru->ruh->rus[new_ru->rgidx] = ret_ru;
        new_ru->ruh->curr_ru = ret_ru;
        new_ru->ruh->ruh->rus[new_ru->rgidx] = ret_ru->nvme_ru;
    }

    if (ssd->sp.enable_gc_delay) {
        struct nand_cmd gcw;
        gcw.type = GC_IO;
        gcw.cmd = NAND_WRITE;
        gcw.stime = 0;
        ssd_advance_status(ssd, &new_ppa, &gcw);
    }

    new_lun = get_lun(ssd, &new_ppa);
    new_lun->gc_endtime = new_lun->next_lun_avail_time;
    return ret_ru;
}

/*
 * clean_one_block_fdp_style - GC one block: read valid pages and write to
 * new RU
 */
static int clean_one_block_fdp_style(struct ssd *ssd, struct ppa *ppa,
                                     FemuReclaimUnit **new_ru)
{
    struct ssdparams *spp = &ssd->sp;
    struct nand_page *pg_iter;
    int cnt = 0;

    for (int pg = 0; pg < spp->pgs_per_blk; pg++) {
        ppa->g.pg = pg;
        pg_iter = get_pg(ssd, ppa);
        ftl_assert(pg_iter->status != PG_FREE);
        if (pg_iter->status == PG_VALID) {
            gc_read_page(ssd, ppa);
            *new_ru = gc_write_page_fdp_style(ssd, ppa,*new_ru);

            if (*new_ru == NULL) {
                ftl_err("clean_one_block_fdp_style: GC failed during page migration\n");
                return -1;
            }
           
            //gc_write_page_fdp_style(ssd, ppa, new_ru);
            cnt++;
        }
    }
    ftl_assert(get_blk(ssd, ppa)->vpc == cnt);
    return cnt;
}

/*
 * mark_ru_free - reset a victim RU to free state after GC
 */
static void mark_ru_free(struct ssd *ssd, uint16_t rgid,
                         FemuReclaimUnit *ru)
{
    struct ssdparams *spp = &ssd->sp;
    struct ru_mgmt *rm = ssd->rg[rgid].ru_mgmt;
    struct ppa ppa;

    ftl_assert(ru != NULL);

    for (int i = 0; i < ru->n_lines; i++) {
        ru->lines[i]->ipc = 0;
        ru->lines[i]->vpc = 0;
        ru->lines[i]->pos = 0;
        ppa.g.blk = ru->lines[i]->id;
        for (int ch = 0; ch < spp->nchs; ch++) {
            for (int lun = 0; lun < spp->luns_per_ch; lun++) {
                ppa.g.ch = ch;
                ppa.g.lun = lun;
                ppa.g.pl = 0;
                mark_block_free(ssd, &ppa);
            }
        }
    }

    ru->vpc = 0;
    ru->ipc = 0;
    ru->pos = 0;
    ru->next_line_index = 1;
    ru->utilization = 0.0f;
    ru->my_cb = 0.0f;
    ru->erase_cnt++;
    ru->chance_token = 0;

    fdp_set_ru_write_pointer(ssd, ru);

    /* restore ruamw to initial value */
    ftl_assert(ru->nvme_ru != NULL);
    ftl_assert(ru->ruh != NULL);
    ftl_assert(ru->ruh->ruh != NULL);
    ru->nvme_ru->ruamw = ru->ruh->ruh->ruamw;

    /* remove from CB pqueue if present */
    if (rm->victim_ru_cb && ru->pos) {
        pqueue_remove(rm->victim_ru_cb, ru);
    }

    QTAILQ_INSERT_TAIL(&rm->free_ru_list, ru, entry);
    rm->free_ru_cnt++;
    ftl_log("FDP[GC_FREE_RU] rg=%u freed_ru=%u free_now=%lu victim=%d full=%d erase_cnt=%d\n",
            rgid, ru->ruidx, rm->free_ru_cnt, rm->victim_ru_cnt,
            rm->full_ru_cnt, ru->erase_cnt);
}

/*
 * do_gc_fdp_style - FDP garbage collection: select victim RU, migrate valid
 * pages to GC RU, then free the victim
 */
static int do_gc_fdp_style(struct ssd *ssd, uint16_t rgid, uint16_t ruhid,
                           bool force)
{
    struct ssdparams *spp = &ssd->sp;
    FemuReclaimUnit *victim_ru;
    FemuReclaimUnit *new_ru;
    struct nand_lun *lunp;
    struct ppa ppa = {0};
    int vpc_cnt = 0;
    int blk_cnt = 0;

    victim_ru = select_victim_ru(ssd, rgid, ruhid, force);
    if (!victim_ru) {
        fdp_log_ru_transition(ssd, rgid,
                              ((uint16_t)ruhid < ssd->nruhs) ?
                              &ssd->ruhs[ruhid] : NULL,
                              NULL,
                              force ? "FGC_NO_VICTIM" : "BGC_NO_VICTIM");
        return -1;
    }

    /*
     * Select GC destination RU based on RUH isolation type:
     * - Initially Isolated (II): GC writes go to the last RUH (GC RUH)
     * - Persistently Isolated (PI): GC writes go to same RUH's gc_ru
     */
    /*
     * Select GC destination RU.
     *
     * Design principle: GC writes compete for the same write frontier
     * as host writes.  We use the victim RUH's current active RU
     * (curr_ru) as the GC destination.  This avoids allocating a
     * dedicated gc_ru, which would consume a free RU and could cause
     * deadlock when free_ru_cnt is low.
     *
     * For PI (Persistently Isolated) RUHs: write migrated pages back
     * into the same RUH's curr_ru, maintaining stream isolation.
     * For II (Initially Isolated) RUHs: write to the last RUH's curr_ru
     * (the convention for II GC isolation).
     *
     * If curr_ru is the same as victim_ru (the RUH only has one RU),
     * we cannot GC without first getting a free RU.  In that case,
     * if no free RU is available, we skip this victim.
     */
    FemuRuHandle *victim_ruh = victim_ru->ruh;
    FemuRuHandle *dest_ruh;

    if (victim_ruh->ruh_type == NVME_RUHT_PERSISTENTLY_ISOLATED) {
        dest_ruh = victim_ruh;
    } else {
        /* II: use last RUH as GC destination */
        dest_ruh = &ssd->ruhs[ssd->nruhs - 1];
    }

    /* Use dest_ruh's curr_ru as GC destination */
    new_ru = dest_ruh->curr_ru;
    if (!new_ru || new_ru == victim_ru || new_ru->vpc + new_ru->ipc >= new_ru->npages) {
        /*
         * Destination RUH has no active RU, or its only RU is the
         * victim itself.  Try to allocate a fresh free RU for it.
         */
        FemuReclaimUnit *fresh = fdp_get_new_ru(ssd, rgid, dest_ruh->ruhid);
        if (!fresh) {
            /* No free RU available at all; defer this GC cycle */
            struct ru_mgmt *rm = ssd->rg[rgid].ru_mgmt;
            fdp_log_ru_transition(ssd, rgid, dest_ruh, victim_ru,
                                  force ? "FGC_NO_DEST_RU" :
                                          "BGC_NO_DEST_RU");
            pqueue_insert(rm->victim_ru_pq, victim_ru);
            rm->victim_ru_cnt++;
            return -1;
        }
        dest_ruh->rus[rgid] = fresh;
        dest_ruh->curr_ru = fresh;
        dest_ruh->ruh->rus[rgid] = fresh->nvme_ru;
        new_ru = fresh;
    }

    /* sanity: don't GC an active RU */
    if (victim_ru == victim_ru->ruh->curr_ru) {
        ftl_err("Victim RU %d is active, skipping GC\n", victim_ru->ruidx);
        return -1;
    }

    FDP_TRACE(ssd, "GC_START rgid=%u ruhid=%u victim_ru=%u "
              "victim_vpc=%d isolation=%s dest_ru=%u\n",
              rgid, ruhid, victim_ru->ruidx, victim_ru->vpc,
              (victim_ruh->ruh_type == NVME_RUHT_PERSISTENTLY_ISOLATED) ?
              "PI" : "II", new_ru->ruidx);

    ftl_debug("GC: victim ru %d (vpc=%d, ruh=%d), gc_ru %d (ruh=%d)\n",
              victim_ru->ruidx, victim_ru->vpc, victim_ru->ruh->ruhid,
              new_ru->ruidx, new_ru->ruh->ruhid);

    /* migrate valid pages from victim RU */
    for (int i = 0; i < spp->lines_per_ru; i++) {
        struct line *victim_line = victim_ru->lines[i];
        ppa.g.blk = victim_line->id;
        for (int ch = 0; ch < spp->nchs; ch++) {
            for (int lun = 0; lun < spp->luns_per_ch; lun++) {
                ppa.g.ch = ch;
                ppa.g.lun = lun;
                ppa.g.pl = 0;
                lunp = get_lun(ssd, &ppa);
                vpc_cnt += clean_one_block_fdp_style(ssd, &ppa, &new_ru);
                blk_cnt++;
                mark_block_free(ssd, &ppa);
                if (spp->enable_gc_delay) {
                    struct nand_cmd gce;
                    gce.type = GC_IO;
                    gce.cmd = NAND_ERASE;
                    gce.stime = 0;
                    ssd_advance_status(ssd, &ppa, &gce);
                }
                lunp->gc_endtime = lunp->next_lun_avail_time;
            }
        }
    }

    /* update FDP statistics: media bytes written (GC writes) */
    uint64_t gc_bytes = (uint64_t)vpc_cnt * spp->secsz * spp->secs_per_pg;
    uint64_t erase_bytes = (uint64_t)blk_cnt * spp->secsz * spp->secs_per_pg
                           * spp->pgs_per_blk;

    FDP_TRACE(ssd, "GC_DONE victim_ru=%u pages_migrated=%d "
              "blocks_erased=%d mbmw_delta=%lu mbe_delta=%lu\n",
              victim_ru->ruidx, vpc_cnt, blk_cnt, gc_bytes, erase_bytes);
    nvme_fdp_stat_inc(&ssd->n->subsys->endgrp.fdp.mbmw, gc_bytes);
    nvme_fdp_stat_inc(&victim_ru->ruh->mbmw, gc_bytes);
    nvme_fdp_stat_inc(&victim_ru->ruh->ruh->mbmw, gc_bytes);
    nvme_fdp_stat_inc(&ssd->n->subsys->endgrp.fdp.mbe, erase_bytes);
    nvme_fdp_stat_inc(&victim_ru->ruh->mbe, erase_bytes);
    nvme_fdp_stat_inc(&victim_ru->ruh->ruh->mbe, erase_bytes);

    if (ssd->ruhs[victim_ru->ruh->ruhid].ru_in_use_cnt > 0) {
        ssd->ruhs[victim_ru->ruh->ruhid].ru_in_use_cnt--;
    }
    ssd->ruhs[victim_ru->ruh->ruhid].ruh_live_pages_cnt -= vpc_cnt;

    /* generate controller event for RU change due to GC */
    if (ssd->n->subsys) {
        NvmeEnduranceGroup *endgrp = &ssd->n->subsys->endgrp;
        NvmeRuHandle *nvme_ruh = victim_ru->ruh->ruh;
        if (nvme_ruh &&
            (nvme_ruh->event_filter >>
             nvme_fdp_evf_shifts[FDP_EVT_RUH_IMPLICIT_RU_CHANGE]) & 0x1) {
            NvmeFdpEvent *e = ftl_fdp_alloc_event(ssd,
                                    &endgrp->fdp.ctrl_events);
            e->type = FDP_EVT_RUH_IMPLICIT_RU_CHANGE;
            e->flags = FDPEF_LV;
            e->rgid = cpu_to_le16(rgid);
            e->ruhid = victim_ru->ruh->ruhid;
        }
    }

    mark_ru_free(ssd, rgid, victim_ru);
    return 0;
}

/*
 * ssd_stream_write - FDP write path: placement-aware page allocation
 */
static uint64_t ssd_stream_write(FemuCtrl *n, struct ssd *ssd,
                                 NvmeRequest *req)
{
    NvmeNamespace *ns = req->ns;
    struct ssdparams *spp = &ssd->sp;
    FemuReclaimGroup *rg;
    FemuRuHandle *ruh;
    FemuReclaimUnit *ru;

    uint64_t lba = req->slba;
    int len = req->nlb;
    uint64_t start_lpn = lba / spp->secs_per_pg;
    uint64_t end_lpn = (lba + len - 1) / spp->secs_per_pg;
    struct ppa ppa;
    uint64_t lpn;
    uint64_t curlat = 0, maxlat = 0;
    int r;

    /* parse placement info from request */
    uint16_t pid = req->fdp_dspec;
    uint8_t dtype = req->fdp_dtype;
    uint16_t ph, rgid, ruhid;

    if (dtype != NVME_DIRECTIVE_DATA_PLACEMENT ||
        !nvme_parse_pid(ns, pid, &ph, &rgid)) {
        /* generate INVALID_PID event if placement was attempted */
        if (dtype == NVME_DIRECTIVE_DATA_PLACEMENT && ssd->n->subsys) {
            NvmeEnduranceGroup *endgrp = &ssd->n->subsys->endgrp;
            NvmeRuHandle *def_ruh = &endgrp->fdp.ruhs[ns->fdp.phs[0]];
            if ((def_ruh->event_filter >>
                 nvme_fdp_evf_shifts[FDP_EVT_INVALID_PID]) & 0x1) {
                NvmeFdpEvent *e = ftl_fdp_alloc_event(ssd,
                                        &endgrp->fdp.host_events);
                e->type = FDP_EVT_INVALID_PID;
                e->flags = FDPEF_PIV | FDPEF_NSIDV;
                e->pid = cpu_to_le16(pid);
                e->nsid = cpu_to_le32(ns->id);
            }
        }
        ph = 0;
        rgid = 0;
    }

    ruhid = ns->fdp.phs[ph];
    /* safety: ruhid must be within bounds (nvme_parse_pid ensures ph is valid) */
    if (unlikely(ruhid >= (uint16_t)ssd->nruhs)) {
        ftl_err("ssd_stream_write: ruhid %u >= nruhs %lu, clamping to 0\n",
                (unsigned)ruhid, (unsigned long)ssd->nruhs);
        ruhid = 0;
    }
    rg = &ssd->rg[rgid];
    ruh = &ssd->ruhs[ruhid];

    FDP_TRACE(ssd, "WRITE lpn=%lu-%lu dtype=%u dspec=0x%x ph=%u "
              "ruhid=%u rgid=%u\n", start_lpn, end_lpn, dtype, pid,
              ph, ruhid, rgid);

    /*
     * Ensure this RUH has an active RU.  After a sequential fill,
     * curr_ru may be NULL (cleared by fdp_advance_ru_pointer when it
     * enqueued the last RU into full_ru_list and could not allocate a
     * fresh one).  Run foreground GC first so we have a free RU.
     */
    if (unlikely(!ruh->curr_ru)) {
        fdp_log_ru_transition(ssd, rgid, ruh, NULL,
                              "WRITE_NO_CURR_RU_BEFORE_FGC");
        /* try to free space via GC before allocating */
        int max_fg_gc = (int)(ssd->nrg > 0 ?
            ssd->rg[0].ru_mgmt->tt_rus : 64);
        for (int gi = 0; gi < max_fg_gc && !ruh->curr_ru; gi++) {
            r = do_gc_fdp_style(ssd, rgid, ruhid, true);
            if (r == -1) break;
            /* GC may have freed a RU; try to grab it */
            FemuReclaimUnit *fresh = fdp_get_new_ru(ssd, rgid, ruhid);
            if (fresh) {
                ruh->rus[rgid] = fresh;
                ruh->ruh->rus[rgid] = fresh->nvme_ru;
                ruh->curr_ru = fresh;
            }
        }
        if (!ruh->curr_ru) {
            ftl_err("ssd_stream_write: no RU for ruh %d after GC\n", ruhid);
            fdp_log_ru_transition(ssd, rgid, ruh, NULL,
                                  "WRITE_NO_RU_AFTER_FGC");
            return 0; /* return zero latency; write will be retried by GC */
        }
    }
    ru = ruh->curr_ru;

    if (end_lpn >= spp->tt_pgs) {
        ftl_err("start_lpn=%" PRIu64 ",tt_pgs=%d\n", start_lpn, spp->tt_pgs);
    }

    /* foreground GC if needed; cap iterations to avoid infinite loop */
    {
        int fg_gc_iters = 0;
        int max_fg_gc = (int)(ssd->nrg > 0 ?
            ssd->rg[0].ru_mgmt->tt_rus : 64);
        while (should_gc_high_fdp_style(ssd) >= 0 &&
               fg_gc_iters < max_fg_gc) {
            r = do_gc_fdp_style(ssd, rgid, ruhid, true);
            if (r == -1) {
                break;
            }
            fg_gc_iters++;
        }
    }

    for (lpn = start_lpn; lpn <= end_lpn; lpn++) {
        /*
         * If curr_ru becomes NULL mid-write (RU filled and no free RU
         * available), run GC inline to reclaim space.  This acts as
         * natural backpressure: the write blocks until GC frees a RU.
         */
        while (!ruh->curr_ru) {
            r = do_gc_fdp_style(ssd, rgid, ruhid, true);
            if (r == 0) {
                FemuReclaimUnit *fresh = fdp_get_new_ru(ssd, rgid, ruhid);
                if (fresh) {
                    ruh->rus[rgid] = fresh;
                    ruh->ruh->rus[rgid] = fresh->nvme_ru;
                    ruh->curr_ru = fresh;
                    ru = fresh;
                }
            }
            if (!ruh->curr_ru) {
                /* GC made no progress; give up on remaining pages */
                ftl_err("ssd_stream_write: stall at lpn %lu, no free RU\n",
                        lpn);
                fdp_log_ru_transition(ssd, rgid, ruh, NULL,
                                      "WRITE_STALL_NO_RU");
                return maxlat;
            }
        }
        ru = ruh->curr_ru;

        ppa = get_maptbl_ent(ssd, lpn);
        if (mapped_ppa(&ppa)) {
            mark_page_invalid_fdp(ssd, &ppa);
            set_rmap_ent(ssd, INVALID_LPN, &ppa);
        }

        ppa = fdp_get_new_page(ssd, ru);
        set_maptbl_ent(ssd, lpn, &ppa);
        set_rmap_ent(ssd, lpn, &ppa);
        mark_page_valid_fdp(ssd, &ppa, ru);

        FDP_TRACE(ssd, "ALLOC lpn=%lu ruhid=%u ru=%u "
                  "ppa(ch=%u/lun=%u/blk=%u/pg=%u) ruamw=%lu\n",
                  lpn, ruh->ruhid, ru->ruidx,
                  (unsigned)ppa.g.ch, (unsigned)ppa.g.lun,
                  (unsigned)ppa.g.blk, (unsigned)ppa.g.pg,
                  ru->nvme_ru ? ru->nvme_ru->ruamw : 0UL);

        /* decrement ruamw for this RU */
        if (ru->nvme_ru && ru->nvme_ru->ruamw > 0) {
            ru->nvme_ru->ruamw--;
        }

        /* advance RU write pointer; may allocate new RU */
        FemuReclaimUnit *ret = fdp_advance_ru_pointer(ssd, rg, ruh, ru, 0);
        if (ret && ret != ruh->curr_ru) {
            ruh->rus[rgid] = ret;
            ruh->curr_ru = ret;
            ruh->ruh->rus[rgid] = ret->nvme_ru;
            ru = ret;
        } else if (!ret) {
            /*
             * fdp_advance_ru_pointer cleared curr_ru (no free RU).
             * The while loop at the top of next iteration will handle it.
             */
            ru = NULL;
        }

        struct nand_cmd swr;
        swr.type = USER_IO;
        swr.cmd = NAND_WRITE;
        swr.stime = req->stime;
        curlat = ssd_advance_status(ssd, &ppa, &swr);
        maxlat = (curlat > maxlat) ? curlat : maxlat;
    }

    return maxlat;
}

/*
 * nvme_do_write_fdp - top-level FDP write: stats + stream write
 */
uint64_t nvme_do_write_fdp(FemuCtrl *n, NvmeRequest *req, uint64_t slba,
                           uint32_t nlb)
{
    NvmeNamespace *ns = req->ns;
    struct ssd *ssd = n->ssd;
    struct ssdparams *spp = &ssd->sp;
    uint64_t data_bytes;
    //ftl_log("FDP WRITE entered: slba=%lu nlb=%u dtype=%u dspec=%u\n",
        // slba, nlb, req->fdp_dtype, req->fdp_dspec);

    /* update FDP host bytes written stats */
    data_bytes = (uint64_t)nlb * spp->secsz;
    nvme_fdp_stat_inc(&ns->endgrp->fdp.hbmw, data_bytes);
    nvme_fdp_stat_inc(&ns->endgrp->fdp.mbmw, data_bytes);

    /* per-RUH stats */
    uint16_t pid = req->fdp_dspec;
    uint8_t dtype = req->fdp_dtype;
    uint16_t ph, rg, ruhid;

    if (dtype != NVME_DIRECTIVE_DATA_PLACEMENT ||
        !nvme_parse_pid(ns, pid, &ph, &rg)) {
        ph = 0;
        rg = 0;
    }
    ruhid = ns->fdp.phs[ph];
    nvme_fdp_stat_inc(&ssd->ruhs[ruhid].hbmw, data_bytes);
    nvme_fdp_stat_inc(&ssd->ruhs[ruhid].ruh->hbmw, data_bytes);
    nvme_fdp_stat_inc(&ssd->ruhs[ruhid].mbmw, data_bytes);
    nvme_fdp_stat_inc(&ssd->ruhs[ruhid].ruh->mbmw, data_bytes);

    return ssd_stream_write(n, ssd, req);
}

/* ========== FDP Init Functions ========== */

/*
 * femu_fdp_init_ru_mgmt - initialize RU management for a reclaim group
 */
static void femu_fdp_init_ru_mgmt(struct ssd *ssd, FemuReclaimGroup *rg)
{
    struct ru_mgmt *rm = rg->ru_mgmt;

    rm->tt_rus = rg->tt_nru;
    rm->free_ru_cnt = rg->tt_nru;
    rm->victim_ru_cnt = 0;
    rm->full_ru_cnt = 0;
    rm->custom_gc_threshold = 0;

    /* default GC strategy */
    rm->mgmt_type = GC_GLOBAL_GREEDY;

    rm->is_gc_triggered = false;
    rm->is_force_gc_triggered = false;
    rm->waf_score_global = 0.0f;
    rm->waf_score_transitory = 0.0f;
    rm->utilization_overall = 0.0f;

    QTAILQ_INIT(&rm->free_ru_list);
    QTAILQ_INIT(&rm->full_ru_list);

    rm->victim_ru_pq = pqueue_init(rm->tt_rus, victim_ru_cmp_pri,
                                   victim_ru_get_pri, victim_ru_set_pri,
                                   victim_ru_get_pos, victim_ru_set_pos);

    rm->victim_ru_cb = pqueue_init(rm->tt_rus, victim_ru_cmp_pri_by_cb,
                                   victim_ru_get_pri_by_cb,
                                   victim_ru_set_pri_by_cb,
                                   victim_ru_get_pos, victim_ru_set_pos);
}

/*
 * femu_fdp_init_ssd_reclaim_unit - initialize one RU with lines and wptr
 */
static void femu_fdp_init_ssd_reclaim_unit(struct ssd *ssd,
                                           FemuReclaimUnit *femu_ru,
                                           int rgidx, int index)
{
    struct ssdparams *spp = &ssd->sp;
    struct write_pointer *wpp;

    femu_ru->n_lines = spp->lines_per_ru;
    femu_ru->next_line_index = 1;
    femu_ru->vpc = 0;
    femu_ru->ipc = 0;
    femu_ru->ssd_wptr = g_malloc0(sizeof(struct write_pointer));
    femu_ru->npages = spp->lines_per_ru * spp->pgs_per_line;

    wpp = femu_ru->ssd_wptr;
    femu_ru->lines = g_malloc0(femu_ru->n_lines * sizeof(struct line *));
    for (int i = 0; i < femu_ru->n_lines; i++) {
        femu_ru->lines[i] = get_next_free_line(ssd);
        if (!femu_ru->lines[i]) {
            ftl_err("FDP: no free line for RU %d (rg %d, line %d/%d)\n",
                    index, rgidx, i, femu_ru->n_lines);
            abort();
        }
        femu_ru->lines[i]->my_ru = femu_ru;
    }
    wpp->curline = femu_ru->lines[0];
    wpp->ch = 0;
    wpp->lun = 0;
    wpp->pl = 0;
    wpp->blk = wpp->curline->id;
    wpp->pg = 0;
}

/*
 * femu_fdp_ssd_init_reclaim_group - init all RGs and their RU pools
 */
static void femu_fdp_ssd_init_reclaim_group(FemuCtrl *n, struct ssd *ssd)
{
    NvmeSubsystem *subsys = n->subsys;
    uint64_t rgs = subsys->params.fdp.nrg;
    FemuReclaimGroup *rg;
    uint64_t tt_nru = ssd->sp.total_ru_cnt;

    ftl_assert(tt_nru > 0);

    ssd->rg = g_malloc0(rgs * sizeof(FemuReclaimGroup));
    ssd->nrg = rgs;
    ssd->rus = g_malloc0(rgs * sizeof(FemuReclaimUnit *));

    for (int i = 0; i < (int)rgs; i++) {
        rg = &ssd->rg[i];
        rg->rgidx = i;
        rg->tt_nru = tt_nru / rgs;
        ssd->rus[i] = g_malloc0(tt_nru * sizeof(FemuReclaimUnit));
        rg->rus = ssd->rus[i];
        rg->ru_mgmt = g_malloc0(sizeof(struct ru_mgmt));
        femu_fdp_init_ru_mgmt(ssd, rg);
        fdp_log("Allocated %lu RUs to rg[%d]\n", tt_nru, i);
    }

    /* link NvmeReclaimUnit pointers and init each SSD-level RU */
    NvmeReclaimUnit **russ = subsys->endgrp.fdp.rus;
    if (russ) {
        for (int i = 0; i < (int)rgs; i++) {
            rg = &ssd->rg[i];
            rg->ru_mgmt->free_ru_cnt = 0;
            for (int j = 0; j < rg->tt_nru; j++) {
                rg->rus[j].rgidx = i;
                rg->rus[j].nvme_ru = &russ[i][j];
                rg->rus[j].ruidx = j;
                femu_fdp_init_ssd_reclaim_unit(ssd, &rg->rus[j], i, j);
                QTAILQ_INSERT_TAIL(&rg->ru_mgmt->free_ru_list,
                                   &rg->rus[j], entry);
                rg->ru_mgmt->free_ru_cnt++;
            }
            rg->ru_mgmt->gc_thres_pcent =
                n->bb_params.gc_thres_pcent / 100.0;
            rg->ru_mgmt->gc_thres_pcent_high =
                n->bb_params.gc_thres_pcent_high / 100.0;
            rg->ru_mgmt->gc_thres_rus =
                (uint64_t)((1 - rg->ru_mgmt->gc_thres_pcent) *
                           rg->tt_nru);
            rg->ru_mgmt->gc_thres_rus_high =
                (uint64_t)((1 - rg->ru_mgmt->gc_thres_pcent_high) *
                           rg->tt_nru);
            ftl_log("rg[%d] gc threshold (%d%%) %lu/%d RU\n",
                    i, n->bb_params.gc_thres_pcent,
                    rg->ru_mgmt->gc_thres_rus, rg->tt_nru);
            ftl_log("rg[%d] gc threshold_high (%d%%) %lu/%d RU\n",
                    i, n->bb_params.gc_thres_pcent_high,
                    rg->ru_mgmt->gc_thres_rus_high, rg->tt_nru);

            /* apply configured GC strategy */
            rg->ru_mgmt->mgmt_type = n->bb_params.gc_strategy;
            ftl_log("rg[%d] gc strategy=%d\n", i,
                    rg->ru_mgmt->mgmt_type);
        }
    }
}

/*
 * femu_fdp_ssd_init_ru_handles - init FemuRuHandle for each namespace PH
 */
static void femu_fdp_ssd_init_ru_handles(FemuCtrl *n, struct ssd *ssd)
{
    NvmeNamespace *ns = &n->namespaces[0];
    NvmeSubsystem *subsys = n->subsys;
    NvmeEnduranceGroup *endgrp = &subsys->endgrp;
    uint16_t nruh = subsys->params.fdp.nruh;
    uint16_t ph, *ruhid;

    ssd->ruhs = g_malloc0(nruh * sizeof(FemuRuHandle));
    ssd->nruhs = nruh;
    ruhid = ns->fdp.phs;

    for (ph = 0; ph < ns->fdp.nphs; ph++, ruhid++) {
        uint16_t i = *ruhid;
        NvmeRuHandle *nvme_ruh = &endgrp->fdp.ruhs[i];

        ssd->ruhs[i].ruh = nvme_ruh;
        ssd->ruhs[i].ruh_type = nvme_ruh->ruht;
        ssd->ruhs[i].ruhid = i;
        ssd->ruhs[i].ruh_live_pages_cnt = 0;
        ssd->ruhs[i].ru_in_use_cnt = 0;
        ssd->ruhs[i].curr_rg = 0;
        ssd->ruhs[i].hbmw = 0;
        ssd->ruhs[i].mbmw = 0;
        ssd->ruhs[i].mbe = 0;

        /* allocate per-RG RU pointer array */
        ssd->ruhs[i].rus = g_malloc0(sizeof(FemuReclaimUnit *) *
                                     endgrp->fdp.nrg);
        for (int j = 0; j < (int)endgrp->fdp.nrg; j++) {
            ssd->ruhs[i].rus[j] = fdp_get_new_ru(ssd, j, i);
            ssd->ruhs[i].rus[j]->ruh = &ssd->ruhs[i];
            ssd->ruhs[i].ruh->rus[j] = ssd->ruhs[i].rus[j]->nvme_ru;
            ssd->ruhs[i].curr_ru = ssd->ruhs[i].rus[j];
        }

        /* PI type RUHs get their own ru_mgmt for per-RUH victim queues */
        if (nvme_ruh->ruht == NVME_RUHT_PERSISTENTLY_ISOLATED) {
            ssd->ruhs[i].ru_mgmt = g_malloc0(sizeof(struct ru_mgmt));
            ssd->ruhs[i].ru_mgmt->mgmt_type = n->bb_params.gc_strategy;
            ssd->ruhs[i].ru_mgmt->victim_ru_cnt = 0;
            ssd->ruhs[i].ru_mgmt->full_ru_cnt = 0;
            ssd->ruhs[i].ru_mgmt->custom_gc_threshold = 0;
            QTAILQ_INIT(&ssd->ruhs[i].ru_mgmt->free_ru_list);
            QTAILQ_INIT(&ssd->ruhs[i].ru_mgmt->full_ru_list);
            ssd->ruhs[i].ru_mgmt->victim_ru_pq =
                pqueue_init(ssd->rg[0].tt_nru, victim_ru_cmp_pri,
                            victim_ru_get_pri, victim_ru_set_pri,
                            victim_ru_get_pos, victim_ru_set_pos);
            ssd->ruhs[i].ru_mgmt->victim_ru_cb =
                pqueue_init(ssd->rg[0].tt_nru, victim_ru_cmp_pri_by_cb,
                            victim_ru_get_pri_by_cb,
                            victim_ru_set_pri_by_cb,
                            victim_ru_get_pos, victim_ru_set_pos);
        }

        ftl_log("FDP: ruh[%d] type=%d, curr_ru=%d (line=%d)\n",
                i, ssd->ruhs[i].ruh_type, ssd->ruhs[i].curr_ru->ruidx,
                ssd->ruhs[i].curr_ru->lines[0]->id);
    }
}

/*
 * ssd_init_fdp_params - compute FDP-specific SSD parameters
 */
static void ssd_init_fdp_params(struct ssdparams *spp, FemuCtrl *n)
{
    NvmeSubsystem *subsys = n->subsys;
    NvmeEnduranceGroup *endgrp = &subsys->endgrp;
    uint64_t runs = endgrp->fdp.runs;

    /* lines_per_ru: how many lines (superblocks) per reclaim unit */
    spp->lines_per_ru = 1; /* M1: 1 line per RU for simplicity */

    /*
     * Compute total RU count from device geometry:
     * total_ru = tt_lines / lines_per_ru
     * Clamp to endgrp->fdp.nru to avoid overflowing NvmeReclaimUnit array
     * allocated in nvme_subsys_setup_fdp().
     */
    spp->total_ru_cnt = spp->tt_lines / spp->lines_per_ru;

    if (endgrp->fdp.nru == 0) {
        endgrp->fdp.nru = spp->total_ru_cnt;
    } else if (spp->total_ru_cnt > (int)endgrp->fdp.nru) {
        ftl_log("FDP: clamping total_ru from %d to %lu (endgrp.nru)\n",
                spp->total_ru_cnt, (unsigned long)endgrp->fdp.nru);
        spp->total_ru_cnt = endgrp->fdp.nru;
    }

    ftl_log("FDP params: lines_per_ru=%d, total_ru=%d, runs=%lu\n",
            spp->lines_per_ru, spp->total_ru_cnt, (unsigned long)runs);
}

/*
 * ssd_reset_maptbl - clear entire mapping table (used by FDP trim)
 */
static void ssd_reset_maptbl(struct ssd *ssd)
{
    struct ssdparams *spp = &ssd->sp;

    for (int i = 0; i < spp->tt_pgs; i++) {
        ssd->maptbl[i].ppa = UNMAPPED_PPA;
        ssd->rmap[i] = INVALID_LPN;
        ssd->maptbl[i].lineptr = NULL;
        ssd->cb_rmap_hi[i] = INVALID_LPN;
        ssd->cb_valid_mask[i] = 0;
        ssd->cb_lpn_mask[i] = 0;
    }
}

/*
 * ssd_trim_fdp_style - FDP deallocate: erase all, reset all RUs and stats
 */
static void ssd_trim_fdp_style(FemuCtrl *n, NvmeRequest *req, uint64_t slba,
                               uint32_t nlb)
{
    struct ssd *ssd = n->ssd;
    struct ssdparams *spp = &ssd->sp;
    struct ppa ppa;
    NvmeEnduranceGroup *endgrp = &n->subsys->endgrp;
    FemuReclaimUnit *v_ru;
    struct nand_lun *lunp;
    NvmeRuHandle *ruh;
    int rg_idx;

    /* erase all blocks */
    for (int ch = 0; ch < spp->nchs; ch++) {
        for (int lun = 0; lun < spp->luns_per_ch; lun++) {
            for (int blk = 0; blk < spp->blks_per_pl; blk++) {
                ppa.g.ch = ch;
                ppa.g.lun = lun;
                ppa.g.pl = 0;
                ppa.g.blk = blk;
                lunp = get_lun(ssd, &ppa);
                mark_block_free(ssd, &ppa);
                if (spp->enable_gc_delay) {
                    struct nand_cmd gce;
                    gce.type = GC_IO;
                    gce.cmd = NAND_ERASE;
                    gce.stime = 0;
                    ssd_advance_status(ssd, &ppa, &gce);
                }
                lunp->gc_endtime = lunp->next_lun_avail_time;
            }
        }
    }

    /* drain victim and full RU queues for all reclaim groups */
    for (rg_idx = 0; rg_idx < (int)ssd->nrg; rg_idx++) {
        struct ru_mgmt *rm = ssd->rg[rg_idx].ru_mgmt;
        while ((v_ru = pqueue_peek(rm->victim_ru_pq)) != NULL) {
            pqueue_remove(rm->victim_ru_pq, v_ru);
            rm->victim_ru_cnt--;
            mark_ru_free(ssd, v_ru->rgidx, v_ru);
        }
        while ((v_ru = QTAILQ_FIRST(&rm->full_ru_list)) != NULL) {
            QTAILQ_REMOVE(&rm->full_ru_list, v_ru, entry);
            rm->full_ru_cnt--;
            mark_ru_free(ssd, v_ru->rgidx, v_ru);
        }
    }

    /* reset active RUs and stats for each RUH across all RGs */
    ruh = endgrp->fdp.ruhs;
    for (int i = 0; i < (int)endgrp->fdp.nruh; i++, ruh++) {
        ruh->hbmw = 0;
        ruh->mbmw = 0;
        ruh->mbe = 0;
        ssd->ruhs[i].hbmw = 0;
        ssd->ruhs[i].mbmw = 0;
        ssd->ruhs[i].mbe = 0;
        if (ssd->ruhs[i].curr_ru) {
            mark_ru_free(ssd, ssd->ruhs[i].curr_ru->rgidx,
                         ssd->ruhs[i].curr_ru);
        }
        ssd->ruhs[i].curr_ru = NULL;
        for (rg_idx = 0; rg_idx < (int)ssd->nrg; rg_idx++) {
            ssd->ruhs[i].rus[rg_idx] =
                fdp_get_new_ru(ssd, rg_idx, ssd->ruhs[i].ruhid);
            ssd->ruhs[i].ruh->rus[rg_idx] =
                ssd->ruhs[i].rus[rg_idx]->nvme_ru;
        }
        /* primary RG (index 0) is the active one */
        ssd->ruhs[i].curr_ru = ssd->ruhs[i].rus[0];
    }

    ssd_reset_maptbl(ssd);

    endgrp->fdp.hbmw = 0;
    endgrp->fdp.mbmw = 0;
    endgrp->fdp.mbe = 0;

    ftl_log("FDP TRIM: all RUs reset\n");
}


static void ssd_trim_for_Buddy(FemuCtrl *n, NvmeRequest *req)
{
    struct ssd *ssd = n->ssd;
    struct ssdparams *spp = &ssd->sp;
    struct ppa ppa;
    struct nand_lun *lunp;
    struct line* line;
    /* erase all blocks */
    for (int ch = 0; ch < spp->nchs; ch++) {
        for (int lun = 0; lun < spp->luns_per_ch; lun++)
        {
            for (int pl = 0 ; pl < spp->pls_per_lun; pl++)
            {
                for (int blk = 0; blk < spp->blks_per_pl; blk++)
                {
                    ppa.g.ch = ch;
                    ppa.g.lun = lun;
                    ppa.g.pl = pl;
                    ppa.g.blk = blk;
                    lunp = get_lun(ssd, &ppa);
                    mark_block_free(ssd, &ppa);
                    lunp->gc_endtime = lunp->next_lun_avail_time;
                }
            }
        }
    }

    /* drain victim and full line queues for all lines */
    for (int i= 0 ; i <spp->nchs; i++)
    {
        for (int j = 0 ; j < spp->luns_per_ch; j++)
        {
            struct line_mgmt *lm = &ssd->pm[i][j].lm;
            buddy_reset_expansion_state(&ssd->pm[i][j]);
            ppa.g.ch = i;
            ppa.g.lun = j;
            while ((line = QTAILQ_FIRST(&lm->full_large_line_list)) != NULL) {
                QTAILQ_REMOVE(&lm->full_large_line_list, line, entry);
                lm->full_large_line_cnt--;
            }
             while ((line = QTAILQ_FIRST(&lm->full_medium_line_list)) != NULL) {
                QTAILQ_REMOVE(&lm->full_medium_line_list, line, entry);
                lm->full_medium_line_cnt--;
            }
            while ((line = QTAILQ_FIRST(&lm->full_small_line_list)) != NULL) {
                QTAILQ_REMOVE(&lm->full_small_line_list, line, entry);
                lm->full_small_line_cnt--;
            }
            while ((line = QTAILQ_FIRST(&lm->free_large_line_list)) != NULL) {
                QTAILQ_REMOVE(&lm->free_large_line_list, line, entry);
                lm->free_large_line_cnt--;
            }
             while ((line = QTAILQ_FIRST(&lm->free_medium_line_list)) != NULL) {
                QTAILQ_REMOVE(&lm->free_medium_line_list, line, entry);
                lm->free_medium_line_cnt--;
            }
            while ((line = QTAILQ_FIRST(&lm->free_small_line_list)) != NULL) {
                QTAILQ_REMOVE(&lm->free_small_line_list, line, entry);
                lm->free_small_line_cnt--;
            }

           while ((line = pqueue_peek(lm->victim_large_line_pq)) != NULL) 
           {
                pqueue_remove(lm->victim_large_line_pq, line);
                lm->victim_large_line_cnt--;
           }
            while ((line = pqueue_peek(lm->victim_medium_line_pq)) != NULL) 
           {
                pqueue_remove(lm->victim_medium_line_pq, line);
                lm->victim_medium_line_cnt--; 
           }
           while ((line = pqueue_peek(lm->victim_small_line_pq)) != NULL) 
           {
                pqueue_remove(lm->victim_small_line_pq, line);
                lm->victim_small_line_cnt--;
           }
            lm->victim_large_line_pq->size = 1;
            lm->victim_medium_line_pq->size = 1;
            lm->victim_small_line_pq->size = 1;
            lm->free_large_line_cnt = 0;
            lm->victim_large_line_cnt = 0;
            lm->full_large_line_cnt = 0;
           for (int k = 0 ; k  < lm->tt_large_lines; k ++)
           {
                line = &lm->large_lines[k];
                line->vpc = 0;
                line->pos = 0;
                line->ipc = 0;
                line->pl = line->base_plane_id;
                line->pg = 0;
                QTAILQ_INSERT_TAIL(&lm->free_large_line_list, line, entry);
                lm->free_large_line_cnt++;
                line->buddy_state = Buddy_Line_Free;
           }
            lm->free_medium_line_cnt = 0;
            lm->victim_medium_line_cnt = 0;
            lm->full_medium_line_cnt = 0;
            for (int k = 0 ; k < lm->tt_medium_lines; k++)
           {
                line = &lm->medium_lines[k];
                line->vpc = 0;
                line->pos = 0;
                line->ipc = 0;
                line->pl = line->base_plane_id;
                line->pg = 0;
                line->buddy_state = Buddy_Line_Unused;
           }
            lm->free_small_line_cnt = 0;
            lm->victim_small_line_cnt = 0;
            lm->full_small_line_cnt = 0;
            for (int k = 0 ; k < lm->tt_small_lines; k++)
           {
                line = &lm->small_lines[k];
                line->vpc = 0;
                line->pos = 0;
                line->ipc = 0;
                line->pl = line->base_plane_id;
                line->pg = 0;
                line->buddy_state = Buddy_Line_Unused;
           }
            struct write_pointer_for_Buddy *wpp = &ssd->pm[i][j].wptr;
            wpp->large_superblock = NULL;
            wpp->medium_superblock = NULL;
            wpp->small_superblock = NULL;

            if (spp->baseline_large || spp->enbale_copyback)
            {
                wpp->large_superblock = get_free_lines_for_Buddy(ssd, ppa,spp->large_superblock_size);
                if (!wpp->large_superblock) {
                    ftl_err("Buddy TRIM: failed to allocate large superblock ch=%d lun=%d\n",
                            i, j);
                    exit(1);
                }
            }
            else if (spp->baseline_small)
            {
                wpp->small_superblock = get_free_lines_for_Buddy(ssd, ppa,spp->small_superblock_size);
                if (!wpp->small_superblock) {
                    ftl_err("Buddy TRIM: failed to allocate small superblock ch=%d lun=%d\n",
                            i, j);
                    exit(1);
                }
            }
            else if (spp->enable_plan || spp->enable_plan_plus)
            {
                wpp->large_superblock = get_free_lines_for_Buddy(ssd, ppa,spp->large_superblock_size);
                if (!wpp->large_superblock) {
                    ftl_err("Buddy TRIM: failed to allocate plan large superblock ch=%d lun=%d\n",
                            i, j);
                    exit(1);
                }
                wpp->small_superblock = get_free_lines_for_Buddy(ssd, ppa,spp->small_superblock_size);
                if (!wpp->small_superblock) {
                    ftl_err("Buddy TRIM: failed to allocate plan small superblock ch=%d lun=%d\n", i, j);
                    exit(1);
                }
            }
            else 
            {
                wpp->large_superblock = get_free_lines_for_Buddy(ssd, ppa,spp->large_superblock_size);
                if (!wpp->large_superblock) {
                    ftl_err("Buddy TRIM: failed to allocate large superblock ch=%d lun=%d\n",
                            i, j);
                    exit(1);
                }
                wpp->medium_superblock = get_free_lines_for_Buddy(ssd, ppa,spp->medium_superblock_size);
                if (!wpp->medium_superblock) {
                    ftl_err("Buddy TRIM: failed to allocate medium superblock ch=%d lun=%d\n",
                            i, j);
                    exit(1);
                }
                wpp->small_superblock = get_free_lines_for_Buddy(ssd, ppa,spp->small_superblock_size);
                if (!wpp->small_superblock) {
                    ftl_err("Buddy TRIM: failed to allocate small superblock ch=%d lun=%d\n",
                            i, j);
                    exit(1);
                }
            }   
        }
    }
    ssd_reset_maptbl(ssd);
    ssd->buddy_user_write_pages = 0;
    ssd->buddy_gc_write_pages = 0;
    ssd->buddy_next_user_log_pages = 0;
    ssd->buddy_alloc_large_lines = 0;
    ssd->buddy_alloc_medium_lines = 0;
    ssd->buddy_alloc_small_lines = 0;
    ssd->copyback_gc_full_lpn = 0;
    ssd->copyback_gc_partial_lpn = 0;
    ssd->copyback_gc_packed_pages = 0;
    ssd->copyback_gc_saved_pages = 0;
    if (req && req->dsm_ranges)
    {
        g_free(req->dsm_ranges);
        req->dsm_ranges = NULL;
        req->dsm_nr_ranges = 0;
        req->dsm_attributes = 0;
    }
    ftl_log("Buddy TRIM: all lines reset\n");
}

void ssd_reset_buddy_for_mode_switch(FemuCtrl *n)
{
    ssd_trim_for_Buddy(n, NULL);
}

static void *ftl_thread(void *arg)
{
    FemuCtrl *n = (FemuCtrl *)arg;
    struct ssd *ssd = n->ssd;
    NvmeRequest *req = NULL;
    uint64_t lat = 0;
    int rc;
    int i;

    while (!*(ssd->dataplane_started_ptr)) {
        usleep(100000);
    }

    /* FIXME: not safe, to handle ->to_ftl and ->to_poller gracefully */
    ssd->to_ftl = n->to_ftl;
    ssd->to_poller = n->to_poller;

    while (1) {
        for (i = 1; i <= n->nr_pollers; i++) {
            if (!ssd->to_ftl[i] || !femu_ring_count(ssd->to_ftl[i]))
                continue;

            rc = femu_ring_dequeue(ssd->to_ftl[i], (void *)&req, 1);
            if (rc != 1) {
                printf("FEMU: FTL to_ftl dequeue failed\n");
            }

            ftl_assert(req);
            lat = 0;
            switch (req->cmd.opcode) {
            case NVME_CMD_WRITE:
                if (ssd->fdp_enabled)
                {
                    //ftl_log("WRITE path: fdp_enabled=%d slba=%lu nlb=%u\n",
                    //  ssd->fdp_enabled, req->slba, req->nlb);
                    lat = nvme_do_write_fdp(n, req, req->slba, req->nlb);
                  //  lat = 0;
                } else {
                 
                    lat = ssd_write(ssd, req);
                }
                break;
            case NVME_CMD_READ:
                lat = ssd_read(ssd, req);
                break;
            case NVME_CMD_DSM:
                if (ssd->fdp_enabled) {
                     lat = ssd_trim(ssd, req);
                    if(0)ssd_trim_fdp_style(n, req, req->slba, req->nlb);
                   // lat = 0;
                } 
                else if (ssd->sp.enable_Buddy)
                {
                    ssd_trim_for_Buddy(n,req);
                }
                else if (req->dsm_ranges && req->dsm_nr_ranges > 0) {
                    lat = ssd_trim(ssd, req);
                }
                break;
            default:
                ;
            }

            req->reqlat = lat;
            req->expire_time += lat;
            if (req->debug_magic != NVME_REQ_DBG_MAGIC_LIVE ||
                req->debug_in_pq) {
                ftl_log("NVME_REQ_BAD_BEFORE_TO_POLLER req=%p magic=0x%x "
                        "state=%u in_pq=%u poller=%d req_poller=%u "
                        "seq=%" PRIu64 " opcode=%u slba=%" PRIu64
                        " nlb=%u expire=%" PRId64 "\n",
                        req, req->debug_magic, req->debug_state,
                        req->debug_in_pq, i, req->debug_poller,
                        req->debug_seq, req->debug_opcode, req->debug_slba,
                        req->debug_nlb, req->expire_time);
            }
            req->debug_state = NVME_REQ_DBG_TO_POLLER;
            req->debug_poller = i;

            rc = femu_ring_enqueue(ssd->to_poller[i], (void *)&req, 1);
            if (rc != 1) {
                ftl_err("FTL to_poller enqueue failed\n");
                ftl_log("NVME_REQ_TO_POLLER_ENQUEUE_FAILED req=%p rc=%d "
                        "magic=0x%x state=%u in_pq=%u poller=%d "
                        "seq=%" PRIu64 " opcode=%u slba=%" PRIu64
                        " nlb=%u\n",
                        req, rc, req->debug_magic, req->debug_state,
                        req->debug_in_pq, i, req->debug_seq,
                        req->debug_opcode, req->debug_slba, req->debug_nlb);
            }
            /* background GC */
            if (ssd->fdp_enabled) 
            {
                int16_t rgidx;
                /*
                 * Limit GC iterations to avoid infinite loops when all
                 * in-use RUs have 100% valid pages (e.g. during
                 * sequential fill with no overwrites).  In that case
                 * GC makes zero net progress and we must let IO
                 * proceed so the kernel can issue overwrites that
                 * will create the invalidations needed for real GC.
                 */
                int gc_iters = 0;
                int max_gc_iters = (int)(ssd->nrg > 0 ?
                    ssd->rg[0].ru_mgmt->tt_rus : 64);
                while ((rgidx = should_gc_fdp_style(ssd)) >= 0 &&
                       gc_iters < max_gc_iters) {
                    /*
                     * For SOCIAL_WELFARE strategy, pick the RUH with
                     * the most RUs in use (lowest free_ru_cnt).
                     * For all other strategies, ruhid is ignored by
                     * select_victim_ru so 0 is fine.
                     */
                    uint16_t gc_ruhid = 0;
                    struct ru_mgmt *rm = ssd->rg[rgidx].ru_mgmt;
                    if (rm->mgmt_type ==
                        GC_SELECTIVE_RUH_SOCIAL_WELFARE) {
                        uint64_t min_free = UINT64_MAX;
                        for (uint16_t ri = 0;
                             ri < (uint16_t)ssd->nruhs; ri++) {
                            if (!ssd->ruhs[ri].ru_mgmt) {
                                continue;
                            }
                            if (ssd->ruhs[ri].ru_mgmt->free_ru_cnt <
                                min_free) {
                                min_free =
                                    ssd->ruhs[ri].ru_mgmt->free_ru_cnt;
                                gc_ruhid = ri;
                            }
                        }
                    }
                    do_gc_fdp_style(ssd, rgidx, gc_ruhid, false);
                    gc_iters++;
                }
            } 
            else if (ssd->sp.enable_Buddy)
            {
                struct ppa ppa;
                ppa.lineptr =  NULL;
                if (should_gc_for_Buddy(ssd, &ppa))
                {
                    do_gc_for_Buddy(ssd, &ppa, false);
                }
                else if (ssd->sp.enable_expansion_gc) // do expancion GC when idle
                {
                    do_idle_expansion_gc_for_Buddy(ssd);
                }
            }
            else if (should_gc(ssd)) 
            {
                do_gc(ssd, false);
            }
        }
    }

    return NULL;
}
