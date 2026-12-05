/*
 * SPDX-License-Identifier: MIT
 *
 * Canonical Lifted Kernel Module CPU Runtime ABI (`emulator/lifted_kbase_runtime.c`).
 *
 * Compiled into `liblifted_kbase_abi.a` so downstream consumers (such as
 * panthor2kbase) link directly against a single source-of-truth runtime bridge
 * implementing CPU initialization, sanitized heap allocation, call tracing/
 * profiling, zero-copy .rodata mapping, and kernel shim dispatch.
 */
#include "lifted_kbase_cpu.h"
#include "lifted_kbase_vtable.h"
#include "kbase_stub_config.h"
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <elf.h>
#include <string.h>
#include <stdio.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__GLIBC__)
#include <execinfo.h>
#endif

struct MappedKoImage {
    bool attempted;
    bool valid;
    const uint8_t *map_base;
    size_t map_size;
    const uint8_t *rodata_base;
    size_t rodata_size;
};

#define LIFTED_KO_MAX_MAPPED_PROFILES 16U
struct MappedKoEntry {
    uint32_t profile_id;
    const char *profile_name;
    struct MappedKoImage image;
};
static struct MappedKoEntry g_mapped_kos[LIFTED_KO_MAX_MAPPED_PROFILES];
static size_t g_mapped_ko_count = 0;

#define LIFTED_KO_MAX_VTABLES 16U
static const LiftedKbaseKoVtable *g_ko_vtables[LIFTED_KO_MAX_VTABLES];
static size_t g_ko_vtable_count = 0;
static pthread_mutex_t g_ko_vtable_mu = PTHREAD_MUTEX_INITIALIZER;

int lifted_kbase_register_ko_vtable(const LiftedKbaseKoVtable *vt) {
    if (!vt || !vt->profile_name || !vt->profile_name[0]) return -1;
    pthread_mutex_lock(&g_ko_vtable_mu);
    for (size_t i = 0; i < g_ko_vtable_count; ++i) {
        if (strcmp(g_ko_vtables[i]->profile_name, vt->profile_name) == 0) {
            g_ko_vtables[i] = vt;
            pthread_mutex_unlock(&g_ko_vtable_mu);
            return 0;
        }
    }
    if (g_ko_vtable_count >= LIFTED_KO_MAX_VTABLES) {
        pthread_mutex_unlock(&g_ko_vtable_mu);
        return -1;
    }
    g_ko_vtables[g_ko_vtable_count++] = vt;
    pthread_mutex_unlock(&g_ko_vtable_mu);
    return 0;
}

const LiftedKbaseKoVtable *lifted_kbase_find_ko_vtable(const char *profile_name) {
    if (!profile_name || !profile_name[0]) return NULL;
    pthread_mutex_lock(&g_ko_vtable_mu);
    const LiftedKbaseKoVtable *found = NULL;
    for (size_t i = 0; i < g_ko_vtable_count; ++i) {
        if (strcmp(g_ko_vtables[i]->profile_name, profile_name) == 0) {
            found = g_ko_vtables[i];
            break;
        }
    }
    pthread_mutex_unlock(&g_ko_vtable_mu);
    return found;
}

static uint64_t ko_monotonic_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static _Atomic uint32_t g_ko_env_debug_flags = 0;
static pthread_once_t g_ko_debug_env_once = PTHREAD_ONCE_INIT;
static pthread_once_t g_ko_images_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t g_ko_profile_mu = PTHREAD_MUTEX_INITIALIZER;
static atomic_uintptr_t g_ko_trace_sink = 0;

void lifted_ko_set_trace_sink(LiftedKoTraceSinkFn sink) {
    atomic_store_explicit(&g_ko_trace_sink, (uintptr_t)sink, memory_order_release);
}

LiftedKoTraceSinkFn lifted_ko_get_trace_sink(void) {
    return (LiftedKoTraceSinkFn)atomic_load_explicit(&g_ko_trace_sink, memory_order_acquire);
}
static _Atomic size_t g_ko_profile_top_n = 0;

#define LIFTED_KO_MAX_PROFILE_FUNCS 256U
static struct LiftedKoFnProfileEntry g_ko_profile_table[LIFTED_KO_MAX_PROFILE_FUNCS];
static size_t g_ko_profile_count = 0;

static const char *ko_profile_id_str(uint32_t profile_id) {
    switch ((enum LiftedKoProfileId)profile_id) {
    case KO_PROFILE_HUSKY_R54P1:    return "husky_r54p1";
    case KO_PROFILE_GS201_R47P0:    return "gs201_r47p0";
    case KO_PROFILE_GS101_R47P0_JM: return "gs101_r47p0_jm";
    case KO_PROFILE_R44P1:
    default:                        return "r44p1";
    }
}

static uint32_t ko_profile_str_to_id(const char *ko_profile) {
    if (!ko_profile) return KO_PROFILE_R44P1;
    if (strcmp(ko_profile, "husky_r54p1") == 0) return KO_PROFILE_HUSKY_R54P1;
    if (strcmp(ko_profile, "gs201_r47p0") == 0) return KO_PROFILE_GS201_R47P0;
    if (strcmp(ko_profile, "gs101_r47p0_jm") == 0) return KO_PROFILE_GS101_R47P0_JM;
    return KO_PROFILE_R44P1;
}

static void ensure_ko_debug_env_initialized_impl(void) {
    const KbaseStubConfig cfg = kbase_stub_config_from_env();
    atomic_store_explicit(&g_ko_profile_top_n, cfg.ko_profile_top_n, memory_order_relaxed);
    atomic_store_explicit(&g_ko_env_debug_flags, cfg.ko_debug_flags, memory_order_relaxed);
}

static void ensure_ko_debug_env_initialized(void) {
    pthread_once(&g_ko_debug_env_once, ensure_ko_debug_env_initialized_impl);
}

void lifted_ko_set_debug_flags(LiftedKbaseCPU *cpu, uint32_t flags) {
    ensure_ko_debug_env_initialized();
    if (flags & (LIFTED_KO_DEBUG_TRACE_CALLS | LIFTED_KO_DEBUG_PROFILE_CALLS)) {
        flags |= LIFTED_KO_DEBUG_RECORD_STACKFRAMES;
    }
    if (cpu) cpu->ko.debug_flags = flags;
    else atomic_store_explicit(&g_ko_env_debug_flags, flags, memory_order_relaxed);
}

uint32_t lifted_ko_get_debug_flags(const LiftedKbaseCPU *cpu) {
    ensure_ko_debug_env_initialized();
    return (cpu ? cpu->ko.debug_flags : 0U) | atomic_load_explicit(&g_ko_env_debug_flags, memory_order_relaxed);
}

void lifted_ko_reset_profile(void) {
    pthread_mutex_lock(&g_ko_profile_mu);
    memset(g_ko_profile_table, 0, sizeof(g_ko_profile_table));
    g_ko_profile_count = 0;
    pthread_mutex_unlock(&g_ko_profile_mu);
}

size_t lifted_ko_get_profile_entries(struct LiftedKoFnProfileEntry *out_entries, size_t max_entries) {
    pthread_mutex_lock(&g_ko_profile_mu);
    size_t count = g_ko_profile_count;
    size_t n = (count < max_entries) ? count : max_entries;
    if (out_entries && n > 0) {
        memcpy(out_entries, g_ko_profile_table, n * sizeof(struct LiftedKoFnProfileEntry));
    }
    pthread_mutex_unlock(&g_ko_profile_mu);
    return count;
}

static int cmp_ko_profile_desc(const void *a, const void *b) {
    const struct LiftedKoFnProfileEntry *ea = (const struct LiftedKoFnProfileEntry *)a;
    const struct LiftedKoFnProfileEntry *eb = (const struct LiftedKoFnProfileEntry *)b;
    if (ea->total_inclusive_ns != eb->total_inclusive_ns)
        return (ea->total_inclusive_ns < eb->total_inclusive_ns) ? 1 : -1;
    if (ea->call_count != eb->call_count)
        return (ea->call_count < eb->call_count) ? 1 : -1;
    return 0;
}

void lifted_ko_dump_profile(FILE *out) {
    if (!out) out = stderr;
    ensure_ko_debug_env_initialized();
    struct LiftedKoFnProfileEntry sorted[LIFTED_KO_MAX_PROFILE_FUNCS];
    pthread_mutex_lock(&g_ko_profile_mu);
    size_t total = g_ko_profile_count < LIFTED_KO_MAX_PROFILE_FUNCS ? g_ko_profile_count : LIFTED_KO_MAX_PROFILE_FUNCS;
    if (total > 0) {
        memcpy(sorted, g_ko_profile_table, total * sizeof(struct LiftedKoFnProfileEntry));
    }
    pthread_mutex_unlock(&g_ko_profile_mu);
    if (total > 0) {
        qsort(sorted, total, sizeof(struct LiftedKoFnProfileEntry), cmp_ko_profile_desc);
    }
    size_t show_n = total;
    size_t top_n = atomic_load_explicit(&g_ko_profile_top_n, memory_order_relaxed);
    if (top_n > 0 && top_n < show_n) {
        show_n = top_n;
    }
    fprintf(out, "================================================================================\n");
    fprintf(out, " [Lifted mali_kbase.ko Profiler] Function Call & Latency Summary (showing %zu/%zu functions)\n", show_n, total);
    fprintf(out, " %-16s %-42s %8s %12s %12s %10s\n",
            "Profile", "Function", "Calls", "Incl (ns)", "Excl (ns)", "Max (ns)");
    fprintf(out, "--------------------------------------------------------------------------------\n");
    for (size_t i = 0; i < show_n; ++i) {
        const struct LiftedKoFnProfileEntry *e = &sorted[i];
        fprintf(out, " %-16s %-42s %8llu %12llu %12llu %10llu\n",
                e->ko_profile ? e->ko_profile : "r44p1",
                e->fn_name ? e->fn_name : "<unknown>",
                (unsigned long long)e->call_count,
                (unsigned long long)e->total_inclusive_ns,
                (unsigned long long)e->total_exclusive_ns,
                (unsigned long long)e->max_ns);
    }
    fprintf(out, "================================================================================\n");
}

void lifted_ko_trace_fn_enter(LiftedKbaseCPU *cpu, uint32_t profile_id, const char *fn_name, uint64_t entry_pc) {
    if (!cpu) return;
    ensure_ko_debug_env_initialized();
    uint64_t prev_pc = cpu->ko.cur_pc;
    cpu->ko.cur_fn = fn_name;
    cpu->ko.cur_pc = entry_pc;
    LiftedKoTraceSinkFn sink = (LiftedKoTraceSinkFn)atomic_load_explicit(&g_ko_trace_sink, memory_order_acquire);
    if (__builtin_expect(sink != NULL, 0)) {
        sink(ko_profile_id_str(profile_id), fn_name, entry_pc, true, 0);
    }
    uint32_t flags = cpu->ko.debug_flags | atomic_load_explicit(&g_ko_env_debug_flags, memory_order_relaxed);
    if (__builtin_expect(flags == 0U, 1)) return;

    const char *prof_str = ko_profile_id_str(profile_id);
    uint64_t now_ns = (flags & (LIFTED_KO_DEBUG_TRACE_CALLS | LIFTED_KO_DEBUG_PROFILE_CALLS)) ? ko_monotonic_ns() : 0ULL;
    uint32_t depth = cpu->ko.call_depth;
    if (depth < LIFTED_KO_MAX_CALL_FRAMES) {
        struct LiftedKoStackFrame *fr = &cpu->ko.call_frames[depth];
        fr->ko_profile = prof_str;
        fr->fn_name = fn_name;
        fr->entry_pc = entry_pc;
        fr->caller_pc = prev_pc ? prev_pc : cpu->cpu.x[30];
        fr->sp = cpu->cpu.sp;
        fr->fp = cpu->cpu.x[29];
        fr->lr = cpu->cpu.x[30];
        fr->args[0] = cpu->cpu.x[0];
        fr->args[1] = cpu->cpu.x[1];
        fr->args[2] = cpu->cpu.x[2];
        fr->args[3] = cpu->cpu.x[3];
        fr->enter_ns = now_ns;
        fr->child_ns = 0ULL;
    }
    cpu->ko.call_depth = depth + 1U;
    if (cpu->ko.call_depth > cpu->ko.max_call_depth) {
        cpu->ko.max_call_depth = cpu->ko.call_depth;
    }
    if (flags & LIFTED_KO_DEBUG_TRACE_CALLS) {
        char fmt_buf[160];
        char fmt_extra[192];
        const char *fmt_suffix = "";
        int fmt_idx = -1;
        if (fn_name) {
            if (strcmp(fn_name, "printk") == 0 || strcmp(fn_name, "_printk") == 0 ||
                strcmp(fn_name, "vprintk") == 0 || strcmp(fn_name, "panic") == 0 ||
                strcmp(fn_name, "puts") == 0 || strcmp(fn_name, "printf") == 0) {
                fmt_idx = 0;
            } else if (strcmp(fn_name, "dev_err") == 0 || strcmp(fn_name, "_dev_err") == 0 ||
                       strcmp(fn_name, "dev_warn") == 0 || strcmp(fn_name, "_dev_warn") == 0 ||
                       strcmp(fn_name, "dev_info") == 0 || strcmp(fn_name, "_dev_info") == 0 ||
                       strcmp(fn_name, "dev_dbg") == 0 || strcmp(fn_name, "_dev_dbg") == 0 ||
                       strcmp(fn_name, "dev_notice") == 0 || strcmp(fn_name, "_dev_notice") == 0 ||
                       strcmp(fn_name, "dev_crit") == 0 || strcmp(fn_name, "_dev_crit") == 0 ||
                       strcmp(fn_name, "dev_emerg") == 0 || strcmp(fn_name, "_dev_emerg") == 0 ||
                       strcmp(fn_name, "dev_alert") == 0 || strcmp(fn_name, "_dev_alert") == 0 ||
                       strcmp(fn_name, "seq_printf") == 0 || strcmp(fn_name, "seq_vprintf") == 0 ||
                       strcmp(fn_name, "sprintf") == 0 || strcmp(fn_name, "vsprintf") == 0 ||
                       strcmp(fn_name, "kasprintf") == 0 || strcmp(fn_name, "kvasprintf") == 0 ||
                       strcmp(fn_name, "fprintf") == 0 || strcmp(fn_name, "trace_printk") == 0) {
                fmt_idx = 1;
            } else if (strcmp(fn_name, "snprintf") == 0 || strcmp(fn_name, "vsnprintf") == 0 ||
                       strcmp(fn_name, "scnprintf") == 0 || strcmp(fn_name, "vscnprintf") == 0) {
                fmt_idx = 2;
            }
        }
        if (fmt_idx >= 0 && cpu->cpu.x[fmt_idx] >= 0x10000ULL) {
            uintptr_t pg_sz = (uintptr_t)sysconf(_SC_PAGESIZE);
            if (pg_sz == 0) pg_sz = 4096ULL;
            uint64_t addr = cpu->cpu.x[fmt_idx];
            const char *p = (const char *)(uintptr_t)addr;
            uintptr_t last_pg = ~(uintptr_t)0;
            size_t oi = 0;
            for (size_t i = 0; i < 64 && oi + 4 < sizeof(fmt_buf); ++i) {
                uintptr_t cur_addr = (uintptr_t)addr + i;
                uintptr_t pg = cur_addr & ~(pg_sz - 1ULL);
                if (pg != last_pg) {
                    if (msync((void *)pg, pg_sz, MS_ASYNC) != 0) {
                        if (i == 0) { oi = 0; }
                        break;
                    }
                    last_pg = pg;
                }
                unsigned char c = (unsigned char)p[i];
                if (c == '\0') break;
                if (c == '\n') { fmt_buf[oi++] = '\\'; fmt_buf[oi++] = 'n'; }
                else if (c == '\r') { fmt_buf[oi++] = '\\'; fmt_buf[oi++] = 'r'; }
                else if (c == '\t') { fmt_buf[oi++] = '\\'; fmt_buf[oi++] = 't'; }
                else if (c == '\\' || c == '"') { fmt_buf[oi++] = '\\'; fmt_buf[oi++] = (char)c; }
                else if (c >= 0x20 && c < 0x7f) { fmt_buf[oi++] = (char)c; }
                else { fmt_buf[oi++] = '.'; }
                if (i == 63 && p[64] != '\0' && oi + 4 <= sizeof(fmt_buf)) {
                    fmt_buf[oi++] = '.'; fmt_buf[oi++] = '.'; fmt_buf[oi++] = '.';
                }
            }
            fmt_buf[oi] = '\0';
            if (oi > 0) {
                snprintf(fmt_extra, sizeof(fmt_extra), " fmt=\"%s\"", fmt_buf);
                fmt_suffix = fmt_extra;
            }
        }
        fprintf(stderr, "[KO_TRACE] %*s-> %s::%s(x0=0x%llx, x1=0x%llx, x2=0x%llx)%s [pc=0x%06llx sp=0x%llx lr=0x%llx depth=%u]\n",
                (int)(depth * 2U), "", prof_str, fn_name ? fn_name : "<fn>",
                (unsigned long long)cpu->cpu.x[0], (unsigned long long)cpu->cpu.x[1], (unsigned long long)cpu->cpu.x[2],
                fmt_suffix,
                (unsigned long long)entry_pc, (unsigned long long)cpu->cpu.sp, (unsigned long long)cpu->cpu.x[30], depth);
    }
}

void lifted_ko_trace_fn_exit(LiftedKbaseCPU *cpu, uint32_t profile_id, const char *fn_name, uint64_t entry_pc, int64_t ret_val) {
    if (!cpu) return;
    LiftedKoTraceSinkFn sink = (LiftedKoTraceSinkFn)atomic_load_explicit(&g_ko_trace_sink, memory_order_acquire);
    if (__builtin_expect(sink != NULL, 0)) {
        sink(ko_profile_id_str(profile_id), fn_name, entry_pc, false, ret_val);
    }
    uint32_t flags = cpu->ko.debug_flags | atomic_load_explicit(&g_ko_env_debug_flags, memory_order_relaxed);
    if (__builtin_expect(flags == 0U, 1)) return;

    const char *prof_str = ko_profile_id_str(profile_id);
    uint64_t now_ns = (flags & (LIFTED_KO_DEBUG_TRACE_CALLS | LIFTED_KO_DEBUG_PROFILE_CALLS)) ? ko_monotonic_ns() : 0ULL;
    uint64_t elapsed_ns = 0ULL;
    uint64_t excl_ns = 0ULL;

    if (cpu->ko.call_depth > 0U) {
        cpu->ko.call_depth--;
        uint32_t idx = cpu->ko.call_depth;
        if (idx < LIFTED_KO_MAX_CALL_FRAMES) {
            struct LiftedKoStackFrame *fr = &cpu->ko.call_frames[idx];
            if (now_ns >= fr->enter_ns && fr->enter_ns != 0ULL) {
                elapsed_ns = now_ns - fr->enter_ns;
                excl_ns = (elapsed_ns >= fr->child_ns) ? (elapsed_ns - fr->child_ns) : 0ULL;
            }
            if (idx > 0U) {
                cpu->ko.call_frames[idx - 1U].child_ns += elapsed_ns;
                cpu->ko.cur_fn = cpu->ko.call_frames[idx - 1U].fn_name;
                cpu->ko.cur_pc = cpu->ko.call_frames[idx - 1U].entry_pc;
            } else {
                cpu->ko.cur_fn = fn_name;
                cpu->ko.cur_pc = entry_pc;
            }
        }
    }

    if (flags & LIFTED_KO_DEBUG_PROFILE_CALLS) {
        pthread_mutex_lock(&g_ko_profile_mu);
        struct LiftedKoFnProfileEntry *target = NULL;
        for (size_t i = 0; i < g_ko_profile_count; ++i) {
            if (g_ko_profile_table[i].entry_pc == entry_pc &&
                g_ko_profile_table[i].ko_profile == prof_str &&
                (g_ko_profile_table[i].fn_name == fn_name ||
                 (g_ko_profile_table[i].fn_name && fn_name && strcmp(g_ko_profile_table[i].fn_name, fn_name) == 0))) {
                target = &g_ko_profile_table[i];
                break;
            }
        }
        if (!target && g_ko_profile_count < LIFTED_KO_MAX_PROFILE_FUNCS) {
            target = &g_ko_profile_table[g_ko_profile_count++];
            target->ko_profile = prof_str;
            target->fn_name = fn_name;
            target->entry_pc = entry_pc;
        }
        if (target) {
            target->call_count++;
            target->total_inclusive_ns += elapsed_ns;
            target->total_exclusive_ns += excl_ns;
            if (elapsed_ns > target->max_ns) target->max_ns = elapsed_ns;
        }
        pthread_mutex_unlock(&g_ko_profile_mu);
    }

    if (flags & LIFTED_KO_DEBUG_TRACE_CALLS) {
        fprintf(stderr, "[KO_TRACE] %*s<- %s::%s = %lld (0x%llx) [%llu ns]\n",
                (int)(cpu->ko.call_depth * 2U), "", prof_str, fn_name ? fn_name : "<fn>",
                (long long)ret_val, (unsigned long long)ret_val, (unsigned long long)elapsed_ns);
    }
}

static void try_map_ko_image(struct MappedKoImage *img, const char *const *paths, size_t n_paths) {
    if (img->attempted) return;
    img->attempted = true;
    for (size_t p = 0; p < n_paths; ++p) {
        int fd = open(paths[p], O_RDONLY);
        if (fd < 0) continue;
        struct stat st;
        if (fstat(fd, &st) != 0 || st.st_size < 128) { close(fd); continue; }
        void *m = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
        close(fd);
        if (m == MAP_FAILED) continue;
        const uint8_t *b = (const uint8_t *)m;
        const size_t file_sz = (size_t)st.st_size;
        if (file_sz < sizeof(Elf64_Ehdr)) { munmap(m, file_sz); continue; }
        Elf64_Ehdr ehdr;
        memcpy(&ehdr, b, sizeof(ehdr));
        if (memcmp(ehdr.e_ident, ELFMAG, SELFMAG) != 0 ||
            ehdr.e_ident[EI_CLASS] != ELFCLASS64 ||
            ehdr.e_shentsize < sizeof(Elf64_Shdr) ||
            ehdr.e_shnum == 0 ||
            ehdr.e_shstrndx >= ehdr.e_shnum) {
            munmap(m, file_sz);
            continue;
        }
        const uint64_t sh_table_bytes = (uint64_t)ehdr.e_shnum * (uint64_t)ehdr.e_shentsize;
        if (ehdr.e_shoff > file_sz || sh_table_bytes > file_sz - ehdr.e_shoff) {
            munmap(m, file_sz);
            continue;
        }
        Elf64_Shdr shstr_sh;
        memcpy(&shstr_sh, b + ehdr.e_shoff + (size_t)ehdr.e_shstrndx * ehdr.e_shentsize, sizeof(shstr_sh));
        if (shstr_sh.sh_offset > file_sz || shstr_sh.sh_size > file_sz - shstr_sh.sh_offset) {
            munmap(m, file_sz);
            continue;
        }
        const char *shstr = (const char *)(b + shstr_sh.sh_offset);
        const size_t shstr_sz = (size_t)shstr_sh.sh_size;
        for (uint16_t i = 0; i < ehdr.e_shnum; ++i) {
            Elf64_Shdr sh;
            memcpy(&sh, b + ehdr.e_shoff + (size_t)i * ehdr.e_shentsize, sizeof(sh));
            if (sh.sh_name >= shstr_sz) continue;
            const char *sname = shstr + sh.sh_name;
            const size_t max_nlen = shstr_sz - sh.sh_name;
            if (memchr(sname, '\0', max_nlen) == NULL) continue;
            if (strcmp(sname, ".rodata") == 0) {
                if (sh.sh_offset <= file_sz && sh.sh_size <= file_sz - sh.sh_offset) {
                    img->map_base = b;
                    img->map_size = file_sz;
                    img->rodata_base = b + sh.sh_offset;
                    img->rodata_size = (size_t)sh.sh_size;
                    img->valid = true;
                }
                break;
            }
        }
        if (img->valid) return;
        munmap(m, (size_t)st.st_size);
    }
}

static void ensure_ko_images_mapped_impl(void) {
    static const char *const r44_paths[] = {
        "kernel/mali_kbase_mt6878_r44p1.ko",
        "kernel/mali_kbase_gs201_r47p0_csf_5_10_189.ko",
        "../kernel/mali_kbase_mt6878_r44p1.ko",
        "../kernel/mali_kbase_gs201_r47p0_csf_5_10_189.ko",
        "../../kernel/mali_kbase_mt6878_r44p1.ko",
        "../../kernel/mali_kbase_gs201_r47p0_csf_5_10_189.ko",
    };
    static const char *const husky_paths[] = {
        "kernel/mali_kbase_husky_r54p1.ko",
        "kernel/mali_kbase_husky.ko",
        "../kernel/mali_kbase_husky_r54p1.ko",
        "../kernel/mali_kbase_husky.ko",
        "../../kernel/mali_kbase_husky_r54p1.ko",
        "../../kernel/mali_kbase_husky.ko",
    };
    static const char *const gs201_paths[] = {
        "kernel/mali_kbase_gs201_r47p0_csf_5_10_198.ko",
        "../kernel/mali_kbase_gs201_r47p0_csf_5_10_198.ko",
        "../../kernel/mali_kbase_gs201_r47p0_csf_5_10_198.ko",
    };
    static const char *const gs101_paths[] = {
        "kernel/mali_kbase_gs101_r47p0_jm_5_10_198.ko",
        "../kernel/mali_kbase_gs101_r47p0_jm_5_10_198.ko",
        "../../kernel/mali_kbase_gs101_r47p0_jm_5_10_198.ko",
    };
    struct {
        uint32_t id;
        const char *name;
        const char *const *paths;
        size_t path_count;
    } kDefaultKos[] = {
        { KO_PROFILE_R44P1,          "r44p1",          r44_paths,   sizeof(r44_paths) / sizeof(r44_paths[0]) },
        { KO_PROFILE_HUSKY_R54P1,    "husky_r54p1",    husky_paths, sizeof(husky_paths) / sizeof(husky_paths[0]) },
        { KO_PROFILE_GS201_R47P0,    "gs201_r47p0",    gs201_paths, sizeof(gs201_paths) / sizeof(gs201_paths[0]) },
        { KO_PROFILE_GS101_R47P0_JM, "gs101_r47p0_jm", gs101_paths, sizeof(gs101_paths) / sizeof(gs101_paths[0]) },
    };
    g_mapped_ko_count = 0;
    for (size_t i = 0; i < sizeof(kDefaultKos) / sizeof(kDefaultKos[0]) && g_mapped_ko_count < LIFTED_KO_MAX_MAPPED_PROFILES; ++i) {
        struct MappedKoEntry *e = &g_mapped_kos[g_mapped_ko_count++];
        memset(e, 0, sizeof(*e));
        e->profile_id = kDefaultKos[i].id;
        e->profile_name = kDefaultKos[i].name;
        try_map_ko_image(&e->image, kDefaultKos[i].paths, kDefaultKos[i].path_count);
    }
}

static void ensure_ko_images_mapped(void) {
    pthread_once(&g_ko_images_once, ensure_ko_images_mapped_impl);
}

static const struct MappedKoImage *get_mapped_ko_by_id(uint32_t profile_id) {
    for (size_t i = 0; i < g_mapped_ko_count; ++i) {
        if (g_mapped_kos[i].profile_id == profile_id) {
            return &g_mapped_kos[i].image;
        }
    }
    return g_mapped_ko_count > 0 ? &g_mapped_kos[0].image : NULL;
}

bool lifted_ko_is_image_mapped(const char *ko_profile, size_t *out_rodata_size) {
    ensure_ko_images_mapped();
    const struct MappedKoImage *img = get_mapped_ko_by_id(ko_profile_str_to_id(ko_profile));
    if (out_rodata_size) *out_rodata_size = img->valid ? img->rodata_size : 0;
    return img->valid;
}

const void *lifted_ko_rodata_ptr_id(LiftedKbaseCPU *cpu, uint32_t profile_id, uint32_t rodata_offset, const void *fallback_slice) {
    (void)cpu;
    ensure_ko_images_mapped();
    const struct MappedKoImage *img = get_mapped_ko_by_id(profile_id);
    if (img->valid && (size_t)rodata_offset < img->rodata_size) {
        return img->rodata_base + rodata_offset;
    }
    return fallback_slice;
}

const void *lifted_ko_rodata_ptr(LiftedKbaseCPU *cpu, const char *ko_profile, uint32_t rodata_offset, const void *fallback_slice) {
    return lifted_ko_rodata_ptr_id(cpu, ko_profile_str_to_id(ko_profile), rodata_offset, fallback_slice);
}

void lifted_ko_print_stacktrace(LiftedKbaseCPU *cpu, const char *reason, const struct LiftedKoHeapBlockHdr *hdr) {
    fprintf(stderr, "[lifted_ko_violation] %s\n", reason ? reason : "runtime violation");
    if (hdr) {
        fprintf(stderr, "  block seq=%u size=%u state=0x%08x\n", hdr->alloc_seq, hdr->payload_size, hdr->state);
        fprintf(stderr, "  allocated at guest fn=%s pc=0x%llx (host bt[0]=%p)\n",
                hdr->alloc_fn ? hdr->alloc_fn : "<unknown>", (unsigned long long)hdr->alloc_guest_pc, hdr->alloc_host_bt[0]);
        if (hdr->free_guest_pc || hdr->free_fn || hdr->free_host_bt[0]) {
            fprintf(stderr, "  freed     at guest fn=%s pc=0x%llx (host bt[0]=%p)\n",
                    hdr->free_fn ? hdr->free_fn : "<unknown>", (unsigned long long)hdr->free_guest_pc, hdr->free_host_bt[0]);
        }
    }
    if (cpu) {
        fprintf(stderr, "  guest trace: cur_fn=%s cur_pc=0x%llx lr(x30)=0x%llx call_depth=%u\n",
                cpu->ko.cur_fn ? cpu->ko.cur_fn : "<top>", (unsigned long long)cpu->ko.cur_pc,
                (unsigned long long)cpu->cpu.x[30], cpu->ko.call_depth);
        uint32_t lim = (cpu->ko.call_depth < LIFTED_KO_MAX_CALL_FRAMES) ? cpu->ko.call_depth : LIFTED_KO_MAX_CALL_FRAMES;
        for (uint32_t i = lim; i > 0; --i) {
            const struct LiftedKoStackFrame *fr = &cpu->ko.call_frames[i - 1U];
            fprintf(stderr, "    frame[%u] %s::%s (entry_pc=0x%06llx caller_pc=0x%06llx sp=0x%llx fp=0x%llx lr=0x%llx x0=0x%llx x1=0x%llx)\n",
                    i - 1U,
                    fr->ko_profile ? fr->ko_profile : "ko",
                    fr->fn_name ? fr->fn_name : "<fn>",
                    (unsigned long long)fr->entry_pc,
                    (unsigned long long)fr->caller_pc,
                    (unsigned long long)fr->sp,
                    (unsigned long long)fr->fp,
                    (unsigned long long)fr->lr,
                    (unsigned long long)fr->args[0],
                    (unsigned long long)fr->args[1]);
        }
        uintptr_t scs_base = (uintptr_t)&cpu->ko.scs_stack[0];
        if (cpu->cpu.x[18] > scs_base && cpu->cpu.x[18] <= scs_base + sizeof(cpu->ko.scs_stack)) {
            size_t depth = (cpu->cpu.x[18] - scs_base) / sizeof(uint64_t);
            for (size_t i = depth; i > 0; --i) {
                fprintf(stderr, "    scs[%zu] = 0x%llx\n", i - 1, (unsigned long long)cpu->ko.scs_stack[i - 1]);
            }
        }
    }
#if defined(__GLIBC__)
    void *bt[8];
    int n = backtrace(bt, 8);
    char **syms = backtrace_symbols(bt, n);
    if (syms) {
        for (int i = 0; i < n; ++i) fprintf(stderr, "  host[%d] %s\n", i, syms[i]);
        free(syms);
    }
#endif
}

static bool check_redzone_intact(const struct LiftedKoHeapBlockHdr *hdr) {
    size_t aligned_sz = ((size_t)hdr->payload_size + 15U) & ~15ULL;
    const uint8_t *rz = (const uint8_t *)hdr + sizeof(struct LiftedKoHeapBlockHdr) + aligned_sz;
    for (size_t i = 0; i < 16U; ++i) {
        if (rz[i] != LIFTED_KO_REDZONE_BYTE) return false;
    }
    return true;
}

void *lifted_ko_heap_alloc(LiftedKbaseCPU *cpu, size_t sz) {
    size_t aligned_sz = (sz + 15U) & ~15ULL;
    size_t total = sizeof(struct LiftedKoHeapBlockHdr) + aligned_sz + 16U;
    if (!cpu || (size_t)cpu->ko.heap.used + total > sizeof(cpu->ko.heap.arena)) {
        if (cpu) lifted_ko_print_stacktrace(cpu, "HEAP ARENA EXHAUSTION in lifted_ko_heap_alloc", NULL);
        return NULL;
    }
    uint8_t *base = &cpu->ko.heap.arena[cpu->ko.heap.used];
    struct LiftedKoHeapBlockHdr *hdr = (struct LiftedKoHeapBlockHdr *)base;
    memset(hdr, 0, sizeof(*hdr));
    hdr->magic = LIFTED_KO_HEAP_MAGIC;
    hdr->state = LIFTED_KO_STATE_ALLOCATED;
    hdr->payload_size = (uint32_t)sz;
    hdr->alloc_seq = ++cpu->ko.heap.alloc_count;
    hdr->alloc_guest_pc = cpu->ko.cur_pc ? cpu->ko.cur_pc : cpu->cpu.x[30];
    hdr->alloc_fn = cpu->ko.cur_fn ? cpu->ko.cur_fn : "kmalloc";
    hdr->alloc_host_bt[0] = __builtin_return_address(0);
#if defined(__GLIBC__)
    (void)backtrace(hdr->alloc_host_bt, 4);
#endif
    void *payload = base + sizeof(struct LiftedKoHeapBlockHdr);
    memset(payload, 0, aligned_sz);
    memset((uint8_t *)payload + aligned_sz, LIFTED_KO_REDZONE_BYTE, 16U);
    cpu->ko.heap.used += (uint32_t)total;
    return payload;
}

int lifted_ko_heap_free(LiftedKbaseCPU *cpu, void *ptr) {
    if (!cpu || !ptr) return 0;
    uintptr_t p = (uintptr_t)ptr;
    uintptr_t arena_lo = (uintptr_t)&cpu->ko.heap.arena[0];
    uintptr_t arena_hi = arena_lo + sizeof(cpu->ko.heap.arena);
    if (p < arena_lo + sizeof(struct LiftedKoHeapBlockHdr) || p >= arena_hi) {
        lifted_ko_print_stacktrace(cpu, "OUT-OF-ARENA pointer passed to lifted_ko_heap_free", NULL);
        return -1;
    }
    struct LiftedKoHeapBlockHdr *hdr = (struct LiftedKoHeapBlockHdr *)(p - sizeof(struct LiftedKoHeapBlockHdr));
    if (hdr->magic != LIFTED_KO_HEAP_MAGIC) {
        lifted_ko_print_stacktrace(cpu, "HEAP HEADER MAGIC CORRUPTION detected in lifted_ko_heap_free", hdr);
        return -1;
    }
    if (hdr->state == LIFTED_KO_STATE_FREED) {
        cpu->ko.heap.double_free_errors++;
        lifted_ko_print_stacktrace(cpu, "DOUBLE-FREE detected in lifted_ko_heap_free", hdr);
        return -1;
    }
    if (!check_redzone_intact(hdr)) {
        cpu->ko.heap.uaf_errors++;
        lifted_ko_print_stacktrace(cpu, "REDZONE CANARY CORRUPTION detected in lifted_ko_heap_free", hdr);
        return -1;
    }
    hdr->state = LIFTED_KO_STATE_FREED;
    hdr->free_guest_pc = cpu->ko.cur_pc ? cpu->ko.cur_pc : cpu->cpu.x[30];
    hdr->free_fn = cpu->ko.cur_fn ? cpu->ko.cur_fn : "kfree";
    hdr->free_host_bt[0] = __builtin_return_address(0);
#if defined(__GLIBC__)
    (void)backtrace(hdr->free_host_bt, 4);
#endif
    size_t aligned_sz = ((size_t)hdr->payload_size + 15U) & ~15ULL;
    memset(ptr, LIFTED_KO_POISON_FREE_BYTE, aligned_sz);
    cpu->ko.heap.free_count++;
    return 0;
}

bool lifted_ko_heap_reset_if_quiescent(LiftedKbaseCPU *cpu) {
    if (!cpu) return false;
    if (cpu->ko.heap.alloc_count == cpu->ko.heap.free_count && cpu->ko.heap.used > 0U) {
        cpu->ko.heap.used = 0U;
        return true;
    }
    return false;
}

bool lifted_ko_check_mem_access(LiftedKbaseCPU *cpu, const void *ptr, size_t sz, bool is_write) {
    (void)is_write;
    if (!cpu || !ptr || sz == 0) return false;
    uintptr_t p = (uintptr_t)ptr;
    uintptr_t arena_lo = (uintptr_t)&cpu->ko.heap.arena[0];
    uintptr_t arena_hi = arena_lo + cpu->ko.heap.used;
    if (p >= arena_lo && p < arena_hi) {
        size_t off = 0;
        while (off + sizeof(struct LiftedKoHeapBlockHdr) <= cpu->ko.heap.used) {
            struct LiftedKoHeapBlockHdr *hdr = (struct LiftedKoHeapBlockHdr *)&cpu->ko.heap.arena[off];
            if (hdr->magic != LIFTED_KO_HEAP_MAGIC) {
                lifted_ko_print_stacktrace(cpu, "HEAP HEADER MAGIC CORRUPTION in lifted_ko_check_mem_access", hdr);
                break;
            }
            size_t aligned_sz = ((size_t)hdr->payload_size + 15U) & ~15ULL;
            uintptr_t blk_lo = arena_lo + off + sizeof(struct LiftedKoHeapBlockHdr);
            uintptr_t blk_hi = blk_lo + aligned_sz;
            if (p >= blk_lo && p < blk_hi) {
                if (hdr->state == LIFTED_KO_STATE_FREED || p + sz > blk_lo + hdr->payload_size || !check_redzone_intact(hdr)) {
                    cpu->ko.heap.uaf_errors++;
                    lifted_ko_print_stacktrace(cpu, "USE-AFTER-FREE / OOB / REDZONE VIOLATION detected in lifted_ko_check_mem_access", hdr);
                    return false;
                }
                return true;
            }
            off += sizeof(struct LiftedKoHeapBlockHdr) + aligned_sz + 16U;
        }
        cpu->ko.heap.uaf_errors++;
        lifted_ko_print_stacktrace(cpu, "UNALLOCATED / HEADER-ZONE ACCESS in lifted_ko_check_mem_access", NULL);
        return false;
    }
    return true;
}

void lifted_kbase_cpu_init(LiftedKbaseCPU *cpu, void *user_ctx, LiftedKbaseShimHook shim_hook) {
    memset(cpu, 0, sizeof(*cpu));
    cpu->cpu.sp = (uintptr_t)&cpu->ko.stack[sizeof(cpu->ko.stack) - 256];
    cpu->cpu.x[18] = (uintptr_t)&cpu->ko.scs_stack[0];
    cpu->ko.sp_el0 = (uintptr_t)&cpu->ko.task_struct[0];
    cpu->ko.totalram_pages = 2097152ULL; /* 8 GiB in 4K pages */
    cpu->ko.user_ctx = user_ctx;
    cpu->ko.shim_hook = shim_hook;
    /* Linux kernel addr_limit / thread_info.flags = 0 (no TIF_32BIT) */
    *(uint64_t *)(&cpu->ko.task_struct[16]) = ~0ULL;
    /* Direct self-linked list_head for kbase_device_get_list */
    cpu->ko.dev_list_head[0] = (uintptr_t)&cpu->ko.dev_list_head[0];
    cpu->ko.dev_list_head[1] = (uintptr_t)&cpu->ko.dev_list_head[0];
    ensure_ko_debug_env_initialized();
    cpu->ko.debug_flags = g_ko_env_debug_flags;
    ensure_ko_images_mapped();
}

const char *lifted_kernel_shim_id_name(uint32_t shim_id) {
    switch ((enum LiftedKernelShimId)shim_id) {
    case KO_SHIM_INDIRECT_BLR:                    return "__indirect_blr";
    case KO_SHIM_KMALLOC:                         return "__kmalloc";
    case KO_SHIM_KMALLOC_TRACE:                   return "kmalloc_trace";
    case KO_SHIM_KFREE:                           return "kfree";
    case KO_SHIM_MEMSET:                          return "memset";
    case KO_SHIM_MEMCPY:                          return "memcpy";
    case KO_SHIM_COPY_FROM_USER:                  return "_copy_from_user";
    case KO_SHIM_COPY_TO_USER:                    return "_copy_to_user";
    case KO_SHIM_CHECK_OBJECT_SIZE:               return "__check_object_size";
    case KO_SHIM_SW_HWEIGHT64:                    return "__sw_hweight64";
    case KO_SHIM_KBASE_HAS_EXEC_VA_ZONE:          return "kbase_has_exec_va_zone";
    case KO_SHIM_SCNPRINTF:                       return "scnprintf";
    case KO_SHIM_KBASE_DEVICE_GET_LIST:           return "kbase_device_get_list";
    case KO_SHIM_KBASE_CREATE_CONTEXT:            return "kbase_create_context";
    case KO_SHIM_KBASE_DESTROY_CONTEXT:           return "kbase_destroy_context";
    case KO_SHIM_KBASE_MEM_POOL_ALLOC_PAGES:      return "kbase_mem_pool_alloc_pages";
    case KO_SHIM_KERNEL_MAP_USER_IO_PAGES:        return "kernel_map_user_io_pages";
    case KO_SHIM_KBASE_MEM_ALLOC:                 return "kbase_mem_alloc";
    case KO_SHIM_KBASE_MEM_ALIAS:                 return "kbase_mem_alias";
    case KO_SHIM_KBASE_CSF_FIRMWARE_GET_GLB_IFACE: return "kbase_csf_firmware_get_glb_iface";
    case KO_SHIM_CSF_QUEUE_REGISTER_INTERNAL:     return "csf_queue_register_internal";
    case KO_SHIM_CREATE_QUEUE_GROUP:              return "create_queue_group";
    case KO_SHIM_KBASE_CSF_TILER_HEAP_INIT:       return "kbase_csf_tiler_heap_init";
    case KO_SHIM_JD_SUBMIT_ATOM:                  return "jd_submit_atom";
    case KO_SHIM_JD_RUN_ATOM:                     return "jd_run_atom";
    case KO_SHIM_NOOP_EXTERNAL:                   return "__noop_external";
    case KO_SHIM_REGION_FIND_ENCLOSING:           return "kbase_region_tracker_find_region_enclosing_address";
    case KO_SHIM_LIST_ADD_VALID:                  return "__list_add_valid";
    case KO_SHIM_LIST_DEL_ENTRY_VALID:            return "__list_del_entry_valid";
    default:                                      return "unknown";
    }
}

void lifted_kernel_shim_dispatch_id(LiftedKbaseCPU *cpu, uint32_t profile_id, uint32_t shim_id) {
    const char *ko_profile = ko_profile_id_str(profile_id);
    switch ((enum LiftedKernelShimId)shim_id) {
    case KO_SHIM_KMALLOC:
    case KO_SHIM_KMALLOC_TRACE: {
        size_t sz = (shim_id == KO_SHIM_KMALLOC_TRACE) ? (size_t)cpu->cpu.x[2] : (size_t)cpu->cpu.x[0];
        if (sz == 0) sz = 64;
        void *ptr = lifted_ko_heap_alloc(cpu, sz);
        cpu->cpu.x[0] = (uintptr_t)ptr;
        return;
    }
    case KO_SHIM_KFREE:
        (void)lifted_ko_heap_free(cpu, (void *)(uintptr_t)cpu->cpu.x[0]);
        cpu->cpu.x[0] = 0;
        return;
    case KO_SHIM_MEMSET:
        if (cpu->cpu.x[0] && cpu->cpu.x[2]) memset((void *)(uintptr_t)cpu->cpu.x[0], (int)(cpu->cpu.x[1] & 0xFF), (size_t)cpu->cpu.x[2]);
        return;
    case KO_SHIM_MEMCPY:
        if (cpu->cpu.x[0] && cpu->cpu.x[1] && cpu->cpu.x[2]) memcpy((void *)(uintptr_t)cpu->cpu.x[0], (const void *)(uintptr_t)cpu->cpu.x[1], (size_t)cpu->cpu.x[2]);
        return;
    case KO_SHIM_COPY_FROM_USER:
    case KO_SHIM_COPY_TO_USER:
        if (cpu->cpu.x[0] && cpu->cpu.x[1] && cpu->cpu.x[2]) {
            memcpy((void *)(uintptr_t)cpu->cpu.x[0], (const void *)(uintptr_t)cpu->cpu.x[1], (size_t)cpu->cpu.x[2]);
            cpu->cpu.x[0] = 0;
        } else {
            cpu->cpu.x[0] = cpu->cpu.x[2];
        }
        return;
    case KO_SHIM_CHECK_OBJECT_SIZE:
        cpu->cpu.x[0] = 0;
        return;
    case KO_SHIM_SW_HWEIGHT64:
        cpu->cpu.x[0] = (uint64_t)__builtin_popcountll(cpu->cpu.x[0]);
        return;
    case KO_SHIM_KBASE_HAS_EXEC_VA_ZONE: {
        uint64_t v = *(uint64_t *)((uintptr_t)cpu->cpu.x[0] + 37072 + 192);
        cpu->cpu.x[0] = (v != ~0ULL && v != 0ULL) ? 1ULL : 0ULL;
        return;
    }
    case KO_SHIM_SCNPRINTF:
        cpu->cpu.x[0] = 16ULL;
        return;
    case KO_SHIM_KBASE_DEVICE_GET_LIST:
        if (cpu->ko.shim_hook) {
            cpu->ko.shim_hook(cpu, ko_profile, "kbase_device_get_list");
            return;
        }
        cpu->cpu.x[0] = (uintptr_t)&cpu->ko.dev_list_head[0];
        return;
    case KO_SHIM_LIST_ADD_VALID:
    case KO_SHIM_LIST_DEL_ENTRY_VALID:
        cpu->cpu.x[0] = 1;
        return;
    case KO_SHIM_NOOP_EXTERNAL:
        cpu->cpu.x[0] = 0;
        return;
    default:
        if (cpu->ko.shim_hook) {
            cpu->ko.shim_hook(cpu, ko_profile, lifted_kernel_shim_id_name(shim_id));
            return;
        }
        cpu->cpu.x[0] = 0;
        return;
    }
}

void lifted_kernel_shim_dispatch(LiftedKbaseCPU *cpu, const char *ko_profile, const char *callee) {
    uint32_t prof_id = ko_profile_str_to_id(ko_profile);
    if (!callee) { cpu->cpu.x[0] = 0; return; }
    if (strcmp(callee, "__kmalloc") == 0 || strcmp(callee, "vzalloc") == 0) { lifted_kernel_shim_dispatch_id(cpu, prof_id, KO_SHIM_KMALLOC); return; }
    if (strcmp(callee, "kmalloc_trace") == 0 || strcmp(callee, "kmem_cache_alloc_trace") == 0) { lifted_kernel_shim_dispatch_id(cpu, prof_id, KO_SHIM_KMALLOC_TRACE); return; }
    if (strcmp(callee, "kfree") == 0 || strcmp(callee, "vfree") == 0) { lifted_kernel_shim_dispatch_id(cpu, prof_id, KO_SHIM_KFREE); return; }
    if (strcmp(callee, "memset") == 0) { lifted_kernel_shim_dispatch_id(cpu, prof_id, KO_SHIM_MEMSET); return; }
    if (strcmp(callee, "memcpy") == 0) { lifted_kernel_shim_dispatch_id(cpu, prof_id, KO_SHIM_MEMCPY); return; }
    if (strcmp(callee, "__arch_copy_from_user") == 0 || strncmp(callee, "_copy_from_user", 15) == 0) { lifted_kernel_shim_dispatch_id(cpu, prof_id, KO_SHIM_COPY_FROM_USER); return; }
    if (strcmp(callee, "__arch_copy_to_user") == 0 || strncmp(callee, "_copy_to_user", 13) == 0) { lifted_kernel_shim_dispatch_id(cpu, prof_id, KO_SHIM_COPY_TO_USER); return; }
    if (strcmp(callee, "__check_object_size") == 0) { lifted_kernel_shim_dispatch_id(cpu, prof_id, KO_SHIM_CHECK_OBJECT_SIZE); return; }
    if (strcmp(callee, "__sw_hweight64") == 0) { lifted_kernel_shim_dispatch_id(cpu, prof_id, KO_SHIM_SW_HWEIGHT64); return; }
    if (strcmp(callee, "kbase_has_exec_va_zone") == 0) { lifted_kernel_shim_dispatch_id(cpu, prof_id, KO_SHIM_KBASE_HAS_EXEC_VA_ZONE); return; }
    if (strcmp(callee, "scnprintf") == 0) { lifted_kernel_shim_dispatch_id(cpu, prof_id, KO_SHIM_SCNPRINTF); return; }
    if (cpu->ko.shim_hook) { cpu->ko.shim_hook(cpu, ko_profile, callee); return; }
    cpu->cpu.x[0] = 0;
}

uint32_t lifted_kbase_cpu_abi_version(void) {
    return LIFTED_KBASE_CPU_ABI_VERSION;
}
