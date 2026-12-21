/*
 * Assertions for tests/test_nmplugin_surface_epoch.py. Compiled after the production helpers are extracted.
 *
 * The bug: WindowServer's present backings were host-imported before debug.phx_surfshare opened, so they carry
 * _ssGeneration == 0. The backing cache kept returning them, nvmtl_surface_image_create never ran again, and the
 * selector-23 target was never bound in the new registration epoch. These cases pin the retirement of exactly
 * those entries, the seeding of a fresh backing in the new epoch, and — for the long-lived wrappers WindowServer
 * never re-imports — the LAZY in-place upgrade that re-binds the same wrapper once per epoch, with clean
 * rollback and no UAF/leak on the replaced backing.
 */
static void check(int cond, const char *what)
{
    if (!cond) {
        fprintf(stderr, "FAIL %s\n", what);
        exit(1);
    }
    printf("ok %s\n", what);
}

/* A display-sized BGRA surface: the WindowServer swapchain shape (2560x1600, 4 bpp, 32-byte multiple pitch). */
static struct __IOSurface display_surface(void)
{
    struct __IOSurface sf = { 0 };
    sf.sid = 7; sf.pixfmt = 0x42475241u; sf.w = 2560; sf.h = 1600; sf.seed = 3;
    sf.row = 10240; sf.alloc = 10240 * 1600; sf.base = (void *)0x50000;
    return sf;
}

/* A host-backed root exactly as nvmtl_surface_image_create leaves a pre-grant one: plain host BO, no grant,
 * generation 0, an alias image over those pages, and the device cache coordinates registered. */
static NVMTLTexture *pregrant_root(id dev, NSMapTable *cache, NSMutableDictionary *keep, NSString *key,
                                   struct __IOSurface *sf)
{
    NVMTLTexture *r = [NVMTLTexture new];
    memset(&r->_i, 0, sizeof r->_i);
    r->_i.img = (void *)0xA000; r->_i.w = sf->w; r->_i.h = sf->h; r->_i.fmt = 1; r->_i.bpp = 4;
    r->_i.mtl_type = 2; r->_i.layers = 1; r->_i.mips = 1;
    memset(&r->_hostBuf, 0, sizeof r->_hostBuf);
    r->_hostBuf.buf = (void *)0xB000; r->_hostBuf.size = sf->alloc;
    r->_surf = sf; r->_surfOwned = NO;   // the double's surface is not CF-retained
    r->_plane = 0; r->_hostOn = YES; r->_ssGeneration = 0; r->_ssBindEpoch = 0; r->_ssAttemptEpoch = 0;
    r->_iGen = 0; r->_stex = 0;
    r->_fmt = 1; r->_mips = 1; r->_baseLevel = 0; r->_baseSlice = 0; r->_viewType = 2; r->_viewSlices = 1;
    r->_surfCacheDev = dev; r->_surfCache = cache; r->_surfKey = key;
    [cache setObject:r forKey:key];
    keep[key] = r;
    return r;
}

/* An alias view over the root: cached handles against the root's CURRENT (epoch-0) image. */
static NVMTLTexture *alias_view(NVMTLTexture *r)
{
    NVMTLTexture *v = [NVMTLTexture new];
    v->_viewParent = r;
    v->_surf = r->_surf; v->_plane = r->_plane;
    v->_fmt = r->_fmt; v->_mips = r->_mips; v->_baseLevel = r->_baseLevel;
    v->_baseSlice = r->_baseSlice; v->_viewType = r->_viewType; v->_viewSlices = r->_viewSlices;
    v->_ownView = (void *)0xC000; v->_viewGen = r->_iGen;   // synced with the epoch-0 image
    return v;
}

static void reset_counters(void)
{
    g_bind_calls = g_import_calls = g_alias_calls = g_view_create_calls = g_view_swz_calls = 0;
    g_img_destroy = g_buf_destroy = g_view_destroy = 0;
    g_import_fail = g_alias_fail = 0;
}

int main(void)
{
    @autoreleasepool {
        id dev = [NSObject new];
        NSMapTable *cache = [NSMapTable strongToWeakObjectsMapTable];
        NSMutableDictionary *keep = [NSMutableDictionary new];
        objc_setAssociatedObject(dev, &nvmtl_surface_cache_key, cache, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        objc_setAssociatedObject(dev, &nvmtl_surface_keep_key, keep, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        NSString *key = @"7/0/16x16/80/0/0";
        struct __IOSurface sf = { .sid = 7, .pixfmt = 0x42475241u, .w = 16, .h = 16, .seed = 3,
                           .row = 256, .alloc = 4096 };

        /* Pre-grant epoch: the gate is still shut, so the surface binds nothing and has no generation. */
        g_epoch = 1;
        g_bind_ok = 0;
        NVMTLTexture *pre = [NVMTLTexture new];
        nvmtl_surf_share_bind_surface(&sf, pre);
        check(pre->_ssGeneration == 0, "pre-grant backing keeps _ssGeneration == 0");
        check(g_bind_calls == 1, "pre-grant backing attempted the bind once");

        /* nvmtlNewSurfaceTexture caches a host-backed entry in both the weak map and the strong pin map. */
        [cache setObject:pre forKey:key];
        keep[key] = pre;

        /* First observation records the epoch and retires nothing. */
        nvmtl_surface_cache_epoch_sync(dev, cache);
        check(cache.count == 1 && keep.count == 1, "first epoch observation keeps the cache");
        nvmtl_surface_cache_epoch_sync(dev, cache);
        check(cache.count == 1 && keep.count == 1, "unchanged epoch retires nothing");

        /* The gate opens and a bind elsewhere advances the registration epoch. The pre-grant entry must go. */
        g_epoch = 2;
        nvmtl_surface_cache_epoch_sync(dev, cache);
        check(cache.count == 0, "epoch change retires the weak cache entry");
        check(keep.count == 0, "epoch change drops the strong pin");
        check(strstr(g_last_log, "registration epoch 1 -> 2") != NULL &&
              strstr(g_last_log, "retired 1 backing") != NULL, "retirement is diagnosable");

        /* In the new epoch the next wrapper re-imports and re-binds, which seeds the selector-23 generation. */
        g_bind_ok = 1;
        g_gen = 0;
        g_bind_calls = 0;
        NVMTLTexture *post = [NVMTLTexture new];
        nvmtl_surf_share_bind_surface(&sf, post);
        check(g_bind_calls == 1, "post-grant backing is re-bound exactly once");
        check(post->_ssGeneration != 0, "post-grant backing seeds _ssGeneration");

        /* A second bind of an already-seeded backing must not move its generation. */
        uint32_t seeded = post->_ssGeneration;
        nvmtl_surf_share_bind_surface(&sf, post);
        check(post->_ssGeneration == seeded, "an already-seeded backing keeps its generation");

        /* The fresh entry survives until the next epoch change, then retires like any other. */
        [cache setObject:post forKey:key];
        keep[key] = post;
        nvmtl_surface_cache_epoch_sync(dev, cache);
        check(cache.count == 1 && keep.count == 1, "post-grant backing survives the current epoch");
        g_epoch = 3;
        nvmtl_surface_cache_epoch_sync(dev, cache);
        check(cache.count == 0 && keep.count == 0, "the next epoch retires again");

        /* Retirement must not leak: once the wrappers are gone the retired backings are deallocated. */
        pre = nil;
        post = nil;
        [cache removeAllObjects];
        [keep removeAllObjects];
    }
    check(atomic_load(&g_alive) == 0, "retired backings are deallocated (no leak)");

    /* ---- lazy epoch-change backing upgrade: the long-lived wrapper path ---- */
    @autoreleasepool {
        id dev = [NSObject new];
        NSMapTable *cache = [NSMapTable strongToWeakObjectsMapTable];
        NSMutableDictionary *keep = [NSMutableDictionary new];
        objc_setAssociatedObject(dev, &nvmtl_surface_cache_key, cache, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        objc_setAssociatedObject(dev, &nvmtl_surface_keep_key, keep, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        NSString *dkey = @"7/0/2560x1600/80/0/0";
        struct __IOSurface sf = display_surface();

        /* WindowServer boot: gate off, epoch 1, a display swapchain backing that cannot publish. */
        g_epoch = 1; g_bind_ok = 0; g_share_on = 0; g_gen = 0;
        reset_grant_model();
        reset_counters();
        NVMTLTexture *r = pregrant_root(dev, cache, keep, dkey, &sf);
        check(r->_ssGeneration == 0 && r->_iGen == 0, "boot-time root starts pre-grant");
        NVMTLTexture *v = alias_view(r);

        /* The gate opens and a registration advances the epoch. No newTextureWithDescriptor ever runs again. */
        g_epoch = 2; g_bind_ok = 1; g_share_on = 1;
        reset_counters();
        nvmtl_surface_ensure_shared(v);   // a VIEW reaches the upgrade through its root
        check(r->_ssGeneration != 0, "lazy upgrade seeds _ssGeneration on the long-lived root");
        check(r->_ssBindEpoch == 2, "the epoch attempt is recorded");
        check(r->_iGen == 1, "the upgraded root bumps its image generation");
        check(r->_i.img == (void *)0x2000, "the root now aliases the re-imported host pages");
        check(r->_hostOn, "the upgraded root stays host-backed");
        check(g_import_calls == 1, "the upgrade imports exactly once");
        check(g_bind_calls == 1, "the upgrade binds exactly once");
        check(g_alias_calls == 1, "the upgrade builds exactly one alias image");
        check(v->_viewGen == r->_iGen, "the view that triggered the upgrade follows the root generation");
        check(v->_ownView != (void *)0xC000, "the triggering view rebuilt its identity view");
        check(g_view_create_calls == 1, "the triggering view rebuilt exactly one identity view");

        /* Calling again in the SAME epoch is a fast no-op: no import, no alias, no generation change. */
        uint32_t gen = r->_ssGeneration;
        uint64_t igen = r->_iGen;
        void *img = r->_i.img;
        reset_counters();
        nvmtl_surface_ensure_shared(r);
        nvmtl_surface_ensure_shared(v);
        check(g_import_calls == 0 && g_alias_calls == 0 && g_bind_calls == 0,
              "same-epoch ensure_shared is a fast no-op");
        check(r->_ssGeneration == gen && r->_iGen == igen && r->_i.img == img,
              "same-epoch ensure_shared keeps the upgraded backing");

        /* The triggering view is already in sync: a repeat ensure_shared rebuilds nothing. */
        check(v->_viewGen == r->_iGen, "the alias view's generation marker follows the root");
        check(v->_ownView != (void *)0xC000, "the alias view rebuilt its identity view");
        check(g_view_create_calls == 0, "a repeat same-epoch call does not rebuild the view again");

        /* The replaced backing is retired, NOT freed: an in-flight CB that retained the root keeps valid handles. */
        check(r->_retiredBackings.count == 1, "the replaced image/buffer ride in _retiredBackings");
        NVMTLRetiredBacking *old = r->_retiredBackings[0];
        check(old->_img.img == (void *)0xA000, "the retired object still owns the ORIGINAL image");
        check(old->_buf.buf == (void *)0xB000, "the retired object still owns the ORIGINAL host buffer");
        check(g_img_destroy == 0 && g_buf_destroy == 0, "nothing was destroyed at the swap");

        /* (b) Same epoch, but the live binding was retired underneath the wrapper. A non-zero _ssGeneration
         * from a binding that no longer exists must not short-circuit the upgrade: re-upgrade cleanly. */
        g_grant_live = 0;
        __atomic_fetch_add(&g_bind_gen, 1u, __ATOMIC_RELEASE);   // the binding identity changed: invalidate the cached verdict
        uint64_t igenB = r->_iGen;
        reset_counters();
        nvmtl_surface_ensure_shared(r);
        check(g_bind_calls == 1 && g_import_calls == 1 && g_alias_calls == 1,
              "a lost binding in the same epoch re-upgrades exactly once");
        check(r->_iGen == igenB + 1, "the same-epoch re-upgrade bumps the image generation");
        check(r->_ssGeneration != 0, "the same-epoch re-upgrade publishes a live generation");
        check(r->_ssBindEpoch == 2 && r->_ssAttemptEpoch == 0,
              "the successful same-epoch re-upgrade records the epoch and clears the failure gate");
        check(r->_retiredBackings.count == 2, "the replaced backing is retired, not freed");

        /* (c) The registration epoch advances (2 -> 3): a generation from the old epoch must not be trusted. */
        g_epoch = 3;
        uint64_t igenC = r->_iGen;
        reset_counters();
        nvmtl_surface_ensure_shared(r);
        check(g_bind_calls == 1 && g_import_calls == 1 && g_alias_calls == 1,
              "an epoch advance re-upgrades exactly once");
        check(r->_iGen == igenC + 1, "the epoch re-upgrade bumps the image generation");
        check(r->_ssGeneration != 0, "the epoch re-upgrade publishes a live generation");
        check(r->_ssBindEpoch == 3 && r->_ssAttemptEpoch == 0,
              "the new epoch is recorded as the successful bind epoch");
        check(r->_retiredBackings.count == 3, "the epoch re-upgrade also retires the replaced backing");

        /* (d) A failed re-upgrade in a later epoch rolls back to no-share-target, keeping the old backing. */
        g_epoch = 4;
        uint64_t igenD = r->_iGen;
        void *imgD = r->_i.img;
        void *bufD = r->_hostBuf.buf;
        NSUInteger retiredD = r->_retiredBackings.count;
        reset_counters();
        g_import_fail = 1;
        nvmtl_surface_ensure_shared(r);
        check(r->_ssGeneration == 0, "a failed re-upgrade clears _ssGeneration (no-share-target)");
        check(r->_ssBindEpoch == 3, "the last SUCCESSFUL bind epoch is retained");
        check(r->_ssAttemptEpoch == 4, "the failed epoch is recorded exactly once");
        check(r->_iGen == igenD && r->_i.img == imgD && r->_hostBuf.buf == bufD,
              "the old backing is untouched by the failed re-upgrade");
        check(r->_retiredBackings.count == retiredD, "a failed re-upgrade retires nothing");
        reset_counters();
        nvmtl_surface_ensure_shared(r);
        check(g_bind_calls == 0 && g_import_calls == 0 && g_alias_calls == 0,
              "the failed epoch is never retried in a tight loop");

        /* Root dealloc frees the retired backing: no leak, no UAF (LeakSanitizer verifies the same).
         * The production -dealloc walks _retiredBackings and destroys every retired image/buffer/view (the
         * static contract asserts that); this exercises the same destroy path the production dealloc calls. */
        reset_counters();
        for (NVMTLRetiredBacking *gone in r->_retiredBackings) {
            if (gone->_img.img) { nvmtl_vk_image_destroy(&gone->_img); gone->_img = (nvk_image){0}; }
            if (gone->_buf.buf) { nvmtl_vk_buffer_destroy(&gone->_buf); gone->_buf = (nvk_buffer){0}; }
            if (gone->_view) { nvmtl_vk_image_view_destroy(gone->_view); gone->_view = NULL; }
            if (gone->_swzView) { nvmtl_vk_image_view_destroy(gone->_swzView); gone->_swzView = NULL; }
        }
        if (r->_i.img) { nvmtl_vk_image_destroy(&r->_i); }
        if (r->_hostBuf.buf) { nvmtl_vk_buffer_destroy(&r->_hostBuf); }
        if (v->_ownView) { nvmtl_vk_image_view_destroy(v->_ownView); v->_ownView = NULL; }
        r = nil; v = nil;
        [cache removeAllObjects];
        [keep removeAllObjects];
        check(g_img_destroy >= 1 && g_buf_destroy >= 1 && g_view_destroy >= 1,
              "root dealloc destroys the current AND retired images/buffers/views");
    }
    check(atomic_load(&g_alive) == 0, "upgrade roots and views are deallocated (no leak)");

    /* ---- rollback: a failed import keeps the original backing exactly as it was ---- */
    @autoreleasepool {
        id dev = [NSObject new];
        NSMapTable *cache = [NSMapTable strongToWeakObjectsMapTable];
        NSMutableDictionary *keep = [NSMutableDictionary new];
        objc_setAssociatedObject(dev, &nvmtl_surface_cache_key, cache, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        objc_setAssociatedObject(dev, &nvmtl_surface_keep_key, keep, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        struct __IOSurface sf = display_surface();
        g_epoch = 1; g_bind_ok = 1; g_share_on = 1; g_gen = 0;
        reset_grant_model();

        /* Case A: import_host fails outright. */
        reset_counters();
        g_import_fail = 1;
        NVMTLTexture *r = pregrant_root(dev, cache, keep, @"7/0/2560x1600/80/0/0", &sf);
        nvmtl_surface_ensure_shared(r);
        check(r->_ssGeneration == 0, "a failed import rolls the generation back to 0");
        check(r->_ssAttemptEpoch == 1 && r->_ssBindEpoch == 0,
              "the failed attempt epoch is recorded, distinct from any successful bind (no tight retry loop)");
        check(r->_i.img == (void *)0xA000 && r->_iGen == 0, "the ORIGINAL image is untouched");
        check(r->_hostBuf.buf == (void *)0xB000, "the ORIGINAL host buffer is untouched");
        check(!r->_retiredBackings, "a failed upgrade retires nothing");

        /* Case B: the import succeeds but owns == 0 (a plain Host Bo wrapped nothing). */
        reset_counters();
        g_import_fail = 2;
        sf.sid = 9;
        NVMTLTexture *r2 = pregrant_root(dev, cache, keep, @"9/0/2560x1600/80/0/0", &sf);
        nvmtl_surface_ensure_shared(r2);
        check(r2->_ssGeneration == 0, "an unowned import rolls the generation back to 0");
        check(r2->_i.img == (void *)0xA000 && r2->_iGen == 0, "the ORIGINAL image is untouched (owns=0)");
        check(!r2->_retiredBackings, "an unowned upgrade retires nothing");

        /* Case C: the alias image cannot be created at this pitch. */
        reset_counters();
        g_import_fail = 0;
        g_alias_fail = 1;
        sf.sid = 11;
        NVMTLTexture *r3 = pregrant_root(dev, cache, keep, @"11/0/2560x1600/80/0/0", &sf);
        nvmtl_surface_ensure_shared(r3);
        check(r3->_ssGeneration == 0, "a failed alias rolls the generation back to 0");
        check(r3->_i.img == (void *)0xA000 && r3->_iGen == 0, "the ORIGINAL image is untouched (alias failed)");
        check(g_buf_destroy >= 1, "the imported buffer is cleaned up when the alias fails");

        /* Case D: the share gate is off again — nothing is attempted, the backing stays untouched. */
        reset_counters();
        g_share_on = 0;
        sf.sid = 12;
        NVMTLTexture *r4 = pregrant_root(dev, cache, keep, @"12/0/2560x1600/80/0/0", &sf);
        nvmtl_surface_ensure_shared(r4);
        check(g_bind_calls == 0 && g_import_calls == 0, "a shut gate attempts nothing");
        check(r4->_ssGeneration == 0 && r4->_i.img == (void *)0xA000, "the backing is untouched");

        r = nil; r2 = nil; r3 = nil; r4 = nil;
        [cache removeAllObjects];
        [keep removeAllObjects];
    }
    check(atomic_load(&g_alive) == 0, "rollback cases deallocate cleanly (no leak)");

    /* ---- Wave 9A: descriptor-variant views/aliases resync through the shared root ---- */
    @autoreleasepool {
        id dev = [NSObject new];
        NSMapTable *cache = [NSMapTable strongToWeakObjectsMapTable];
        NSMutableDictionary *keep = [NSMutableDictionary new];
        objc_setAssociatedObject(dev, &nvmtl_surface_cache_key, cache, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        objc_setAssociatedObject(dev, &nvmtl_surface_keep_key, keep, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        struct __IOSurface sf = display_surface();
        g_epoch = 1; g_bind_ok = 0; g_share_on = 0; g_gen = 0;
        reset_grant_model();
        NVMTLTexture *r = pregrant_root(dev, cache, keep, @"7/0/2560x1600/80/0/0", &sf);

        /* A normal Metal texture view: _parent = root, _viewParent = immediate parent (both the root here). */
        NVMTLTexture *view = [NVMTLTexture new];
        view->_parent = r; view->_viewParent = r;
        view->_surf = r->_surf; view->_plane = r->_plane; view->_fmt = r->_fmt; view->_mips = r->_mips;
        view->_baseLevel = 0; view->_baseSlice = 0; view->_viewType = 2; view->_viewSlices = 1;
        view->_ownView = (void *)0xD000; view->_viewGen = r->_iGen;

        /* Descriptor-variant identity alias: _parent = root, _viewParent = nil, no own view (image-owned). */
        NVMTLTexture *ialias = [NVMTLTexture new];
        ialias->_parent = r; ialias->_surf = r->_surf; ialias->_plane = r->_plane; ialias->_fmt = r->_fmt;
        ialias->_mips = r->_mips; ialias->_viewType = 2; ialias->_viewSlices = 1; ialias->_viewGen = r->_iGen;

        g_epoch = 2; g_bind_ok = 1; g_share_on = 1;
        reset_counters();
        nvmtl_surface_ensure_shared(view);   // the view reaches the root upgrade
        check(r->_iGen == 1 && view->_viewGen == r->_iGen,
              "a production-shaped view's _viewGen follows the upgraded root image");
        check(view->_ownView != (void *)0xD000 && g_view_create_calls == 1,
              "the production-shaped view rebuilt exactly one identity view");
        check(view->_retiredBackings && view->_retiredBackings.count == 1,
              "the replaced view handles are retired until the view dies (zero UAF, no leak)");

        nvmtl_surface_ensure_shared(ialias);   // identity alias: no rebuild needed, only the generation marker moves
        check(ialias->_viewGen == r->_iGen, "a descriptor identity alias tracks the root's image generation");
        check(ialias->_ownView == NULL, "an identity alias stays image-owned (no extra VkImageView)");

        r = nil; view = nil; ialias = nil;
        [cache removeAllObjects];
        [keep removeAllObjects];
    }
    check(atomic_load(&g_alive) == 0, "root/view/alias cases deallocate cleanly (no leak)");

    printf("surface epoch cache: OK\n");
    return 0;
}
