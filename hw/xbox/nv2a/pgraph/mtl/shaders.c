/*
 * Geforce NV2A PGRAPH Metal Renderer: guest shaders
 *
 * Builds the Metal shaders each draw needs and fills their uniforms. There is
 * no geometry shader stage.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 */

#include "renderer.h"
#include "cache.h"
#include "translate-msl.h"
#include "qemu/fast-hash.h"
#include "qemu/mstring.h"
#include "qemu/timer.h"
#ifdef CONFIG_IOS
#include "ui/xemu-ios-tcg-profile.h"
#include "ui/xemu-ios-qos.h"
#endif

#define MAX_LOGGED_FAILURES 4

/* Kernel startup and the boot animation, with room to spare */
#define BOOT_INTRO_NS (15 * NANOSECONDS_PER_SECOND)

/*
 * Disk cache hits used to be built here, on the assumption that Metal's own
 * cache makes them quick (about 0.1 ms). When that cache is cold (after an iOS
 * update, for one) each takes 50-150 ms and its pipeline about 20 ms, and a
 * new area stalled the game for seconds (log 5cc9eda7: up to 2.8 s between
 * frames, 1-2.7 s of builds per 5 s). They now go to the front of the
 * compiler threads' queue and are waited for briefly (cached_wait_us), so
 * with a warm cache nothing is skipped and with a cold one draws are skipped
 * instead of the game stopping. XEMU_IOS_CACHED_SHADER_WAIT_US (default
 * 4000; 0 builds them here as before).
 *
 * Shaders that are not in the disk cache take tens of milliseconds to
 * translate and compile, and a new pipeline for them about as long. Done on
 * the PFIFO thread under pgraph.lock, that stalls the guest (and, through the
 * BQL its register accesses hold, other devices such as audio). With the
 * compiler thread the work happens there; draws that need it are skipped
 * until it is done.
 *
 * Not during the boot intro: it builds on the PFIFO thread so that no draw is
 * skipped. The animation makes some of its textures once, and a skipped draw
 * leaves them wrong until it ends.
 */
typedef enum CompileJobKind {
    JOB_SHADER,
    JOB_PIPELINE,
    JOB_STOP,
} CompileJobKind;

typedef struct CompileJob {
    CompileJobKind kind;
    MtlBackend *backend;

    /* JOB_SHADER */
    MtlGuestShader *entry;
    bool fragment;
    char *glsl;
    char *path; /* Disk cache file, or NULL */
    /* MSL written without translation, tried before glsl, or NULL */
    char *direct;
    MtlShaderLayout direct_layout;
    /* MSL from the disk cache (layout already in entry), tried first */
    char *cached_msl;
    bool cache_hit; /* cached_msl compiled */

    /* JOB_PIPELINE */
    MtlPipelineSlot *slot;
    MtlPipelineDesc desc;

    bool async; /* Ran on the compiler thread */

    /* Results, accounted for on the PFIFO thread */
    int64_t translate_us, compile_us, pipeline_us;
    char *msl;
    char *error;
    char *direct_error; /* direct did not compile; glsl was used */
} CompileJob;

#define MAX_COMPILER_THREADS 4
#define MAX_LOGGED_VERTEX_SHADERS 200

/*
 * Background shader and pipeline builds. Several threads take jobs from one
 * queue: a new area can bring dozens of new shaders at once, and their
 * draws are skipped until each is built, so building them one at a time
 * made models drop out for seconds (log 196d4b77). Jobs are independent;
 * glslang (after its process init), SPIRV-Cross contexts and MTLDevice
 * compiles are all thread-safe.
 */
struct MtlCompiler {
    QemuThread threads[MAX_COMPILER_THREADS];
    int num_threads;
    GAsyncQueue *jobs;
    GAsyncQueue *done;
};

static void *compiler_thread(void *opaque);

static guint shader_state_hash(gconstpointer key)
{
    return fast_hash(key, sizeof(ShaderState));
}

static gboolean shader_state_equal(gconstpointer a, gconstpointer b)
{
    return !memcmp(a, b, sizeof(ShaderState));
}

static void destroy_guest_shader(gpointer value)
{
    MtlGuestShader *shader = value;

    mtl_shader_destroy(shader->shader);
    g_free(shader);
}

void pgraph_mtl_init_shaders(PGRAPHState *pg)
{
    PGRAPHMtlState *r = pg->mtl_renderer_state;

    pgraph_mtl_translate_init();
    r->shader_cache_dir = pgraph_mtl_cache_open();
    fprintf(stderr, "xemu_ios: metal: shader disk cache %s\n",
            r->shader_cache_dir ? r->shader_cache_dir : "off");
    /* The key is the state held inside the program */
    r->programs = g_hash_table_new_full(shader_state_hash, shader_state_equal,
                                        NULL, g_free);
    /* Keyed by GLSL source */
    r->vertex_shaders = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                              destroy_guest_shader);
    r->fragment_shaders = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                g_free, destroy_guest_shader);

    const char *direct = getenv("XEMU_IOS_METAL_DIRECT_MSL");
    r->direct_msl = direct && !strcmp(direct, "1");
    fprintf(stderr, "xemu_ios: metal: pixel shaders %s\n",
            r->direct_msl ? "written as MSL directly" :
                            "translated through SPIR-V");

    const char *async = getenv("XEMU_IOS_ASYNC_SHADERS");
    if (!async || strcmp(async, "0")) {
        MtlCompiler *compiler = g_new0(MtlCompiler, 1);
        compiler->jobs = g_async_queue_new();
        compiler->done = g_async_queue_new();
        const char *threads = getenv("XEMU_IOS_SHADER_THREADS");
        compiler->num_threads = threads ? atoi(threads) : 3;
        compiler->num_threads =
            MAX(1, MIN(compiler->num_threads, MAX_COMPILER_THREADS));
        for (int i = 0; i < compiler->num_threads; i++) {
            qemu_thread_create(&compiler->threads[i], "mtl_compiler",
                               compiler_thread, compiler,
                               QEMU_THREAD_JOINABLE);
        }
        r->compiler = compiler;
        r->boot_builds_until_ns =
            qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + BOOT_INTRO_NS;
        const char *wait = getenv("XEMU_IOS_CACHED_SHADER_WAIT_US");
        r->cached_wait_us = wait ? MAX(atoi(wait), 0) : 4000;
    }
    if (r->compiler) {
        fprintf(stderr, "xemu_ios: metal: shader builds on %d background "
                "thread(s), after %d s of boot intro on the PFIFO thread\n",
                r->compiler->num_threads,
                (int)(BOOT_INTRO_NS / NANOSECONDS_PER_SECOND));
        if (r->cached_wait_us) {
            fprintf(stderr, "xemu_ios: metal: cached shaders also built in "
                    "the background, waited for up to %.1f ms\n",
                    r->cached_wait_us / 1000.0);
        } else {
            fprintf(stderr, "xemu_ios: metal: cached shaders built on the "
                    "PFIFO thread\n");
        }
    } else {
        fprintf(stderr, "xemu_ios: metal: shader builds on the PFIFO "
                "thread\n");
    }
}

static bool build_in_background(const PGRAPHMtlState *r)
{
    return r->compiler && !r->build_now &&
           qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) >= r->boot_builds_until_ns;
}

static bool build_cached_in_background(const PGRAPHMtlState *r)
{
    return r->cached_wait_us > 0 && build_in_background(r);
}

/*
 * Queue a disk cache hit's job ahead of slower work and wait a little for it.
 * Returns whether it was done in time.
 */
static bool queue_cached_job(PGRAPHMtlState *r, CompileJob *job,
                             const int *ready)
{
    int64_t start = g_get_monotonic_time();
    int64_t end = start + r->cached_wait_us;
    bool done;

    job->async = true;
    r->stats.cached_jobs++;
    g_async_queue_push_front(r->compiler->jobs, job);
    while (!(done = qatomic_load_acquire(ready)) &&
           g_get_monotonic_time() < end) {
        g_usleep(50);
    }
    if (!done) {
        r->stats.cached_late++;
    }
    r->stats.cached_wait_us += g_get_monotonic_time() - start;
    return done;
}

void pgraph_mtl_finalize_shaders(PGRAPHState *pg)
{
    PGRAPHMtlState *r = pg->mtl_renderer_state;

    pgraph_mtl_stop_compiler(pg);
    r->program = NULL;
    g_hash_table_destroy(r->programs);
    g_hash_table_destroy(r->vertex_shaders);
    g_hash_table_destroy(r->fragment_shaders);
    g_free(r->shader_cache_dir);
    pgraph_mtl_translate_finalize();
}

void pgraph_mtl_log_shader_failure(PGRAPHMtlState *r, const char *what,
                                   const char *error, const char *glsl,
                                   const char *msl)
{
    if (r->logged_shader_failures >= MAX_LOGGED_FAILURES) {
        return;
    }
    r->logged_shader_failures++;

    fprintf(stderr, "xemu_ios: metal: %s failed: %s\n", what,
            error ? error : "unknown error");
    if (glsl) {
        fprintf(stderr, "--- GLSL ---\n%s\n", glsl);
    }
    if (msl) {
        fprintf(stderr, "--- MSL ---\n%s\n", msl);
    }
}

static int find_uniform(const MtlShaderLayout *layout, const char *name)
{
    for (unsigned int i = 0; i < layout->num_uniforms; i++) {
        if (!strcmp(layout->uniforms[i].name, name)) {
            return i;
        }
    }
    return -1;
}

/*
 * Fixed function lighting. pgraph_glsl_set_vsh_uniform_values() leaves these
 * unset for vertex programs, which do not read them.
 */
static bool fixed_function_only(int uniform)
{
    switch (uniform) {
    case VshUniform_lightInfiniteDirection:
    case VshUniform_lightInfiniteHalfVector:
    case VshUniform_lightLocalAttenuation:
    case VshUniform_lightLocalPosition:
    case VshUniform_lightType:
    case VshUniform_ltc1:
    case VshUniform_ltctxa:
    case VshUniform_ltctxb:
    case VshUniform_specularParams:
    case VshUniform_specularParamsBack:
        return true;
    default:
        return false;
    }
}

static void copy_uniform(uint8_t *dst, const MtlGuestShader *shader, int i,
                         const UniformInfo *info, const uint8_t *src)
{
    if (shader->locs[i] < 0) {
        return;
    }

    const MtlUniform *u = &shader->layout.uniforms[shader->locs[i]];
    size_t vector_size = u->components * 4;
    size_t vectors = MIN(u->vectors,
                         info->size * info->count / vector_size);

    /* Packed arrays (the vertex constants) in one copy, not per vector */
    if (u->stride == vector_size && vectors > 1) {
        size_t bytes = vectors * vector_size;
        if (u->offset + bytes > shader->layout.uniform_size) {
            bytes = u->offset < shader->layout.uniform_size ?
                (shader->layout.uniform_size - u->offset) /
                    vector_size * vector_size : 0;
        }
        memcpy(dst + u->offset, src, bytes);
        return;
    }

    for (size_t k = 0; k < vectors; k++) {
        size_t at = u->offset + k * u->stride;
        if (at + vector_size > shader->layout.uniform_size) {
            break;
        }
        memcpy(dst + at, src + k * vector_size, vector_size);
    }
}

/*
 * Note which parts of the uniform block no uniform is copied to, by copying
 * ones into zeros. Only those have to be cleared for each draw. Gaps close to
 * each other count as one: what lies between them is copied afterwards.
 */
static void find_gaps(MtlGuestShader *entry, bool fragment)
{
    const UniformInfo *info = fragment ? PshUniformInfo : VshUniformInfo;
    int count = fragment ? PshUniform__COUNT : VshUniform__COUNT;
    size_t size = entry->layout.uniform_size;
    size_t values_size = fragment ? sizeof(PshUniformValues) :
                                    sizeof(VshUniformValues);
    g_autofree uint8_t *block = g_malloc0(size);
    g_autofree uint8_t *ones = g_malloc(values_size);

    memset(ones, 0xff, values_size);
    for (int i = 0; i < count; i++) {
        copy_uniform(block, entry, i, &info[i], ones + info[i].val_offs);
    }

    entry->num_gaps = 0;
    for (size_t at = 0; at < size; at++) {
        if (block[at]) {
            continue;
        }
        size_t end = at + 1;
        while (end < size && !block[end]) {
            end++;
        }
        unsigned int last = entry->num_gaps - 1;
        if (entry->num_gaps &&
            (at - (entry->gaps[last].offset + entry->gaps[last].size) < 64 ||
             entry->num_gaps == MTL_MAX_UNIFORM_GAPS)) {
            entry->gaps[last].size = end - entry->gaps[last].offset;
        } else {
            entry->gaps[entry->num_gaps].offset = at;
            entry->gaps[entry->num_gaps].size = end - at;
            entry->num_gaps++;
        }
        at = end;
    }
}

static void clear_gaps(uint8_t *dst, const MtlGuestShader *shader)
{
    for (unsigned int i = 0; i < shader->num_gaps; i++) {
        memset(dst + shader->gaps[i].offset, 0, shader->gaps[i].size);
    }
}

static void set_locs(MtlGuestShader *entry, bool fragment)
{
    if (fragment) {
        for (int i = 0; i < PshUniform__COUNT; i++) {
            entry->locs[i] =
                find_uniform(&entry->layout, PshUniformInfo[i].name);
        }
    } else {
        for (int i = 0; i < VshUniform__COUNT; i++) {
            entry->locs[i] =
                find_uniform(&entry->layout, VshUniformInfo[i].name);
        }
    }
    find_gaps(entry, fragment);
}

/* Translate, compile and store on disk. Runs on either thread. */
static void run_shader_job(CompileJob *job)
{
    MtlGuestShader *entry = job->entry;

    int64_t start;

    if (job->cached_msl) {
        char message[1024] = "";
        start = g_get_monotonic_time();
        entry->shader = mtl_shader_create(job->backend, job->cached_msl,
                                          message, sizeof(message));
        job->compile_us = g_get_monotonic_time() - start;
        if (entry->shader) {
            job->cache_hit = true;
            set_locs(entry, job->fragment);
            qatomic_store_release(&entry->ready, 1);
            return;
        }
        /* What was cached no longer compiles: build it again */
        memset(&entry->layout, 0, sizeof(entry->layout));
    }

    if (job->direct) {
        char message[1024] = "";
        entry->layout = job->direct_layout;
        start = g_get_monotonic_time();
        entry->shader = mtl_shader_create(job->backend, job->direct, message,
                                          sizeof(message));
        job->compile_us = g_get_monotonic_time() - start;
        if (!entry->shader) {
            job->direct_error = g_strdup(message);
        }
    }

    if (!entry->shader) {
        start = g_get_monotonic_time();
        job->msl = pgraph_mtl_translate_glsl(job->fragment, job->glsl,
                                             MTL_FIRST_TEXTURE_INDEX,
                                             &entry->layout, &job->error);
        job->translate_us = g_get_monotonic_time() - start;

        if (job->msl) {
            char message[1024] = "";
            start = g_get_monotonic_time();
            entry->shader = mtl_shader_create(job->backend, job->msl, message,
                                              sizeof(message));
            job->compile_us += g_get_monotonic_time() - start;
            if (!entry->shader) {
                job->error = g_strdup(message);
            }
        }
    }
    if (entry->shader) {
        /*
         * A fallback is not stored: it is tried, and reported, again next
         * time.
         */
        if (job->path && !job->direct_error) {
            pgraph_mtl_cache_store(job->path, &entry->layout,
                                   job->msl ? job->msl : job->direct);
        }
        set_locs(entry, job->fragment);
    }
    entry->fresh = true;
    qatomic_store_release(&entry->ready, 1);
}

static void run_pipeline_job(CompileJob *job)
{
    char message[1024] = "";
    int64_t start = g_get_monotonic_time();

    job->slot->pipeline = mtl_pipeline_create(job->backend, &job->desc,
                                              message, sizeof(message));
    job->pipeline_us = g_get_monotonic_time() - start;
    if (!job->slot->pipeline) {
        job->error = g_strdup(message);
    }
    qatomic_store_release(&job->slot->ready, 1);
}

/* Statistics and failure messages for a finished job; frees it */
static void finish_job(PGRAPHMtlState *r, CompileJob *job)
{
    if (job->kind == JOB_SHADER) {
        r->stats.translate_us += job->translate_us;
        r->stats.compile_us += job->compile_us;
        if (job->async && !job->cached_msl) {
            /* Otherwise build_program timed it (cached: its wait) */
            r->stats.shader_us += job->translate_us + job->compile_us;
        }
        if (job->cache_hit) {
            r->stats.cache_hits++;
            if (job->fragment) {
                r->stats.fragment_shaders++;
            } else {
                r->stats.vertex_shaders++;
            }
            g_free(job->glsl);
            g_free(job->path);
            g_free(job->direct);
            g_free(job->cached_msl);
            g_free(job);
            return;
        }
        r->stats.cache_misses++;
        if (job->direct_error) {
            r->stats.direct_failed++;
            r->total_direct_failed++;
            pgraph_mtl_log_shader_failure(r, "direct MSL (using SPIR-V)",
                                          job->direct_error, job->glsl,
                                          job->direct);
        } else if (job->direct) {
            r->stats.direct_shaders++;
        }
        if (job->entry->shader) {
            if (job->fragment) {
                r->stats.fragment_shaders++;
            } else {
                r->stats.vertex_shaders++;
            }
        } else {
            r->stats.failed_shaders++;
            r->total_failed_shaders++;
            pgraph_mtl_log_shader_failure(
                r, job->fragment ? "fragment shader" : "vertex shader",
                job->error, job->glsl, job->msl);
        }
    } else if (job->kind == JOB_PIPELINE) {
        r->stats.pipeline_us += job->pipeline_us;
        if (job->slot->pipeline) {
            r->stats.pipelines++;
        } else {
            r->stats.failed_pipelines++;
            r->total_failed_pipelines++;
            pgraph_mtl_log_shader_failure(r, "pipeline", job->error, NULL,
                                          NULL);
        }
    }
    g_free(job->glsl);
    g_free(job->path);
    g_free(job->msl);
    g_free(job->error);
    g_free(job->direct);
    g_free(job->direct_error);
    g_free(job->cached_msl);
    g_free(job);
}

static void *compiler_thread(void *opaque)
{
    MtlCompiler *compiler = opaque;

    xemu_ios_thread_qos(XEMU_IOS_QOS_SHADER, "nv2a.mtl_compiler");
#ifdef CONFIG_IOS
    xemu_ios_profile_register_thread("nv2a.mtl_compiler");
#endif
    while (true) {
        CompileJob *job = g_async_queue_pop(compiler->jobs);
        if (job->kind == JOB_STOP) {
            g_free(job);
            break;
        }
        if (job->kind == JOB_SHADER) {
            run_shader_job(job);
        } else {
            run_pipeline_job(job);
        }
        g_async_queue_push(compiler->done, job);
    }
    return NULL;
}

void pgraph_mtl_collect_compiled(PGRAPHMtlState *r)
{
    CompileJob *job;

    if (!r->compiler) {
        return;
    }
    while ((job = g_async_queue_try_pop(r->compiler->done))) {
        finish_job(r, job);
    }
}

void pgraph_mtl_stop_compiler(PGRAPHState *pg)
{
    PGRAPHMtlState *r = pg->mtl_renderer_state;
    MtlCompiler *compiler = r->compiler;

    if (!compiler) {
        return;
    }
    /* Queued work finishes first: the stop jobs are last in line */
    for (int i = 0; i < compiler->num_threads; i++) {
        CompileJob *stop = g_new0(CompileJob, 1);
        stop->kind = JOB_STOP;
        g_async_queue_push(compiler->jobs, stop);
    }
    for (int i = 0; i < compiler->num_threads; i++) {
        qemu_thread_join(&compiler->threads[i]);
    }

    pgraph_mtl_collect_compiled(r);
    r->compiler = NULL;
    g_async_queue_unref(compiler->jobs);
    g_async_queue_unref(compiler->done);
    g_free(compiler);
}

bool pgraph_mtl_program_ready(const MtlProgram *program)
{
    return qatomic_load_acquire(&program->vsh->ready) &&
           qatomic_load_acquire(&program->psh->ready);
}

void pgraph_mtl_wait_for_build(PGRAPHMtlState *r, const int *ready)
{
    if (qatomic_load_acquire(ready)) {
        return;
    }
    r->stats.waited_builds++;
    while (!qatomic_load_acquire(ready)) {
        g_usleep(100);
    }
}

void pgraph_mtl_build_pipeline(PGRAPHMtlState *r, MtlPipelineSlot *slot,
                               const MtlPipelineDesc *desc, bool async)
{
    CompileJob *job = g_new0(CompileJob, 1);
    job->kind = JOB_PIPELINE;
    job->backend = r->backend;
    job->slot = slot;
    job->desc = *desc;

    if (async && build_in_background(r)) {
        job->async = true;
        r->stats.async_pipelines++;
        g_async_queue_push(r->compiler->jobs, job);
        return;
    }
    if (build_cached_in_background(r)) {
        /* Usually in Metal's cache, but not after an iOS update */
        queue_cached_job(r, job, &slot->ready);
        return;
    }
    r->stats.waited_builds += r->build_now;
    run_pipeline_job(job);
    finish_job(r, job);
}

static MtlShader *compile_msl(PGRAPHMtlState *r, const char *msl,
                              char **error)
{
    int64_t start = g_get_monotonic_time();
    char message[1024] = "";
    MtlShader *shader =
        mtl_shader_create(r->backend, msl, message, sizeof(message));
    if (!shader && error) {
        *error = g_strdup(message);
    }
    r->stats.compile_us += g_get_monotonic_time() - start;
    return shader;
}

/*
 * With direct, that MSL is what identifies the shader and code is only used if
 * it does not compile.
 *
 * Always returns an entry. A disk cache hit is built now (Metal compiles
 * those quickly); a miss is translated on the compiler thread if there is one,
 * and the entry is not ready until then. Its shader is NULL if it could not
 * be built.
 */
static MtlGuestShader *get_shader(PGRAPHMtlState *r, bool fragment,
                                  MString *code, const char *direct,
                                  const MtlShaderLayout *direct_layout)
{
    GHashTable *cache = fragment ? r->fragment_shaders : r->vertex_shaders;
    const char *glsl = mstring_get_str(code);
    const char *key = direct ? direct : glsl;

    MtlGuestShader *entry = g_hash_table_lookup(cache, key);
    if (entry) {
        return entry;
    }
    entry = g_new0(MtlGuestShader, 1);
    g_hash_table_insert(cache, g_strdup(key), entry);

    char *path = r->shader_cache_dir ?
                     pgraph_mtl_cache_path(r->shader_cache_dir, fragment,
                                           key) :
                     NULL;

    if (path) {
        char *msl = pgraph_mtl_cache_load(path, &entry->layout);
        if (msl && build_cached_in_background(r)) {
            CompileJob *job = g_new0(CompileJob, 1);
            job->kind = JOB_SHADER;
            job->backend = r->backend;
            job->entry = entry;
            job->fragment = fragment;
            job->glsl = g_strdup(glsl);
            job->path = path;
            job->cached_msl = msl;
            if (direct) {
                job->direct = g_strdup(direct);
                job->direct_layout = *direct_layout;
            }
            queue_cached_job(r, job, &entry->ready);
            return entry;
        }
        if (msl) {
            entry->shader = compile_msl(r, msl, NULL);
            g_free(msl);
        }
    }

    if (entry->shader) {
        r->stats.cache_hits++;
        if (fragment) {
            r->stats.fragment_shaders++;
        } else {
            r->stats.vertex_shaders++;
        }
        set_locs(entry, fragment);
        g_free(path);
        qatomic_store_release(&entry->ready, 1);
        return entry;
    }

    /* Not cached, or what was cached no longer compiles */
    memset(&entry->layout, 0, sizeof(entry->layout));
    CompileJob *job = g_new0(CompileJob, 1);
    job->kind = JOB_SHADER;
    job->backend = r->backend;
    job->entry = entry;
    job->fragment = fragment;
    job->glsl = g_strdup(glsl);
    job->path = path;
    if (direct) {
        job->direct = g_strdup(direct);
        job->direct_layout = *direct_layout;
    }

    if (build_in_background(r)) {
        job->async = true;
        r->stats.async_shaders++;
        g_async_queue_push(r->compiler->jobs, job);
    } else {
        r->stats.waited_builds += r->build_now;
        run_shader_job(job);
        finish_job(r, job);
    }
    return entry;
}

/* What sets a vertex shader apart, to see what makes a game need many */
static void log_new_vertex_shader(const VshState *vsh, unsigned int number)
{
    const FixedFunctionVshState *ff = &vsh->fixed_function;

    if (number > MAX_LOGGED_VERTEX_SHADERS) {
        return;
    }
    fprintf(stderr,
            "xemu_ios: metal: vertex shader %u: attrs uniform=%04x "
            "compressed=%04x swizzle=%04x fog=%d/%d spec=%d%d%d "
            "point=%d/%.1f",
            number, vsh->uniform_attrs, vsh->compressed_attrs,
            vsh->swizzle_attrs, vsh->fog_enable, vsh->fog_mode,
            vsh->specular_enable, vsh->separate_specular,
            vsh->ignore_specular_alpha, vsh->point_params_enable,
            vsh->point_size);
    if (!vsh->is_fixed_function) {
        fprintf(stderr, " program=%d %08x\n", vsh->programmable.program_length,
                (unsigned int)fast_hash(
                    (const uint8_t *)vsh->programmable.program_data,
                    vsh->programmable.program_length * VSH_TOKEN_SIZE *
                        sizeof(uint32_t)));
        return;
    }
    fprintf(stderr,
            " fixed skin=%d norm=%d light=%d%d eye=%d%d src=%d%d%d%d foggen=%d "
            "texgen=",
            ff->skinning, ff->normalization, ff->lighting, ff->light_two_side,
            ff->local_eye, ff->texgen_infinite_viewer, ff->emission_src,
            ff->ambient_src, ff->diffuse_src, ff->specular_src, ff->foggen);
    for (int i = 0; i < 4; i++) {
        fprintf(stderr, "%d%d%d%d%s", ff->texgen[i][0], ff->texgen[i][1],
                ff->texgen[i][2], ff->texgen[i][3],
                ff->texture_matrix_enable[i] ? "m " : " ");
    }
    fprintf(stderr, "\n");
}

static void build_program(PGRAPHMtlState *r, MtlProgram *program)
{
    int64_t start = g_get_monotonic_time();

    GenVshGlslOptions vsh_opts = {
        .vulkan = true,
        .ubo_binding = MTL_VERTEX_UNIFORM_INDEX,
        /*
         * Hunter goes through hundreds of mixes of lights as things move past
         * them. Each used to be a new shader, about 100 ms to build, with its
         * draws skipped until then (849 in log cf70eeba).
         */
        .light_type_uniform = true,
    };
    MString *vsh_code = pgraph_glsl_gen_vsh(&program->state.vsh, vsh_opts);

    static int shadow_pcf = -1;
    if (shadow_pcf < 0) {
        const char *env = getenv("XEMU_IOS_SHADOW_PCF");
        shadow_pcf = !env || strcmp(env, "0");
    }
    GenPshGlslOptions psh_opts = {
        .vulkan = true,
        .shadow_pcf = shadow_pcf,
        .ubo_binding = MTL_FRAGMENT_UNIFORM_INDEX,
        .tex_binding = MTL_FIRST_TEXTURE_INDEX,
    };
    MString *psh_code = pgraph_glsl_gen_psh(&program->state.psh, psh_opts);

    MtlShaderLayout direct_layout;
    g_autofree char *psh_direct = NULL;
    if (r->direct_msl) {
        psh_direct = pgraph_mtl_gen_psh_msl(&program->state.psh, psh_opts,
                                            &direct_layout);
    }

    MtlShaderLayout direct_vsh_layout;
    g_autofree char *vsh_direct = NULL;
    if (r->direct_msl) {
        vsh_direct = pgraph_mtl_gen_vsh_msl(&program->state.vsh, vsh_opts,
                                            &direct_vsh_layout);
    }

    guint num_vsh = g_hash_table_size(r->vertex_shaders);
    program->vsh = get_shader(r, false, vsh_code, vsh_direct,
                              &direct_vsh_layout);
    if (g_hash_table_size(r->vertex_shaders) > num_vsh) {
        log_new_vertex_shader(&program->state.vsh, num_vsh + 1);
    }
    program->psh = get_shader(r, true, psh_code, psh_direct, &direct_layout);

    mstring_unref(vsh_code);
    mstring_unref(psh_code);
    r->stats.shader_us += g_get_monotonic_time() - start;
}

/*
 * The program for the current state. The attribute masks in pg must already
 * describe the draw.
 */
MtlProgram *pgraph_mtl_get_program(PGRAPHState *pg)
{
    PGRAPHMtlState *r = pg->mtl_renderer_state;

    pgraph_mtl_collect_compiled(r);

    if (r->program &&
        !pgraph_glsl_check_shader_state_dirty(pg, &r->program->state)) {
        return r->program;
    }

    ShaderState state = pgraph_glsl_get_shader_state(pg);
    pgraph_clear_dirty_reg_map(pg);

    MtlProgram *program = g_hash_table_lookup(r->programs, &state);
    if (!program) {
        program = g_new0(MtlProgram, 1);
        memcpy(&program->state, &state, sizeof(state));
        build_program(r, program);
        g_hash_table_insert(r->programs, &program->state, program);
        r->stats.shader_states++;
    }
    r->program = program;
    return program;
}

/* Each buffer must hold its shader's uniform_size bytes. */
void pgraph_mtl_write_uniforms(PGRAPHState *pg, const MtlProgram *program,
                               unsigned int target_half_scale,
                               uint8_t *vertex, uint8_t *fragment)
{
    if (program->vsh->layout.uniform_size) {
        const VshState *state = &program->state.vsh;
        const uint8_t *constants = (const uint8_t *)pg->vsh_constants;
        VshUniformValues values;
        VshUniformLocs locs;

        /* The constants are most of the block: copy them only once, below */
        memcpy(locs, program->vsh->locs, sizeof(locs));
        locs[VshUniform_c] = -1;
        pgraph_glsl_set_vsh_uniform_values(pg, state, locs, &values);

        clear_gaps(vertex, program->vsh);
        for (int i = 0; i < VshUniform__COUNT; i++) {
            const UniformInfo *info = &VshUniformInfo[i];

            if (!state->is_fixed_function && fixed_function_only(i)) {
                continue;
            }
            copy_uniform(vertex, program->vsh, i, info,
                         i == VshUniform_c ? constants :
                             (const uint8_t *)&values + info->val_offs);
        }
    }

    if (program->psh->layout.uniform_size) {
        PshUniformValues values;
        pgraph_glsl_set_psh_uniform_values(pg, program->psh->locs, &values);
        /*
         * Coordinates of linear textures are in guest texels; a render target
         * being sampled has more.
         */
        for (int i = 0; i < 4; i++) {
            const MtlTextureSlot *slot =
                &pg->mtl_renderer_state->texture_slots[i];
            values.texScale[i] = slot->target_half_scale ?
                                     slot->target_half_scale / 2.0f : 1.0f;
        }
        /* The generator assumed the global scale; this target may differ */
        if (program->psh->locs[PshUniform_surfaceScale] != -1) {
            float ratio = target_half_scale / 2.0f / pgraph_surface_scale(pg);
            values.surfaceScale[0][0] *= ratio;
            values.surfaceScale[0][1] *= ratio;
        }
        clear_gaps(fragment, program->psh);
        for (int i = 0; i < PshUniform__COUNT; i++) {
            copy_uniform(fragment, program->psh, i, &PshUniformInfo[i],
                         (const uint8_t *)&values +
                             PshUniformInfo[i].val_offs);
        }
    }
}
