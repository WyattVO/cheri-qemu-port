/*
 * Logging support
 *
 *  Copyright (c) 2003 Fabrice Bellard
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, see <http://www.gnu.org/licenses/>.
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/range.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "qemu/cutils.h"
#include "qemu/log_instr.h"
#include "trace/control.h"
#include "qemu/thread.h"
#include "qemu/lockable.h"
#include "qemu/rcu.h"
#ifdef CONFIG_LINUX
#include <sys/syscall.h>
#endif

typedef struct RCUCloseFILE {
    struct rcu_head rcu;
    FILE *fd;
} RCUCloseFILE;

/* Mutex covering the other global_* variables. */
static QemuMutex global_mutex;
static char *global_filename;
static FILE *global_file;
static __thread FILE *thread_file;
static __thread Notifier qemu_log_thread_cleanup_notifier;

unsigned qemu_loglevel;
static bool log_per_thread;
GArray *debug_regions;

/* Returns true if qemu_log() will really write somewhere. */
bool qemu_log_enabled(void)
{
    return log_per_thread || qatomic_read(&global_file) != NULL;
}

/* Returns true if qemu_log() will write somewhere other than stderr. */
bool qemu_log_separate(void)
{
    if (log_per_thread) {
        return true;
    } else {
        FILE *logfile = qatomic_read(&global_file);
        return logfile && logfile != stderr;
    }
}

static int log_thread_id(void)
{
#ifdef CONFIG_GETTID
    return gettid();
#elif defined(SYS_gettid)
    return syscall(SYS_gettid);
#else
    static int counter;
    return qatomic_fetch_inc(&counter);
#endif
}

static void qemu_log_thread_cleanup(Notifier *n, void *unused)
{
    if (thread_file != stderr) {
        fclose(thread_file);
        thread_file = NULL;
    }
}

/* Lock/unlock output. */

static FILE *qemu_log_trylock_with_err(Error **errp)
{
    FILE *logfile;

    logfile = thread_file;
    if (!logfile) {
        if (log_per_thread) {
            g_autofree char *filename =
                g_strdup_printf(global_filename, log_thread_id());
            logfile = fopen(filename, "w");
            if (!logfile) {
                error_setg_errno(errp, errno,
                                 "Error opening logfile %s for thread %d",
                                 filename, log_thread_id());
                return NULL;
            }
            thread_file = logfile;
            qemu_log_thread_cleanup_notifier.notify = qemu_log_thread_cleanup;
            qemu_thread_atexit_add(&qemu_log_thread_cleanup_notifier);
        } else {
            rcu_read_lock();
            /*
             * FIXME: typeof_strip_qual, as used by qatomic_rcu_read,
             * does not work with pointers to undefined structures,
             * such as we have with struct _IO_FILE and musl libc.
             * Since all we want is a read of a pointer, cast to void**,
             * which does work with typeof_strip_qual.
             */
            logfile = qatomic_rcu_read((void **)&global_file);
            if (!logfile) {
                rcu_read_unlock();
                return NULL;
            }
        }
    }

    qemu_flockfile(logfile);
    return logfile;
}

FILE *qemu_log_trylock(void)
{
    return qemu_log_trylock_with_err(NULL);
}

void qemu_log_unlock(FILE *logfile)
{
    if (logfile) {
        fflush(logfile);
        qemu_funlockfile(logfile);
        if (!log_per_thread) {
            rcu_read_unlock();
        }
    }
}

void qemu_log(const char *fmt, ...)
{
    FILE *f;
    g_autofree const char *timestr = NULL;

    /*
     * Prepare the timestamp *outside* the logging
     * lock so it better reflects when the message
     * was emitted if we are delayed acquiring the
     * mutex
     */
    if (message_with_timestamp) {
        g_autoptr(GDateTime) dt = g_date_time_new_now_utc();
        timestr = g_date_time_format_iso8601(dt);
    }

    f = qemu_log_trylock();
    if (f) {
        va_list ap;

        if (timestr) {
            fprintf(f, "%s ", timestr);
        }

        va_start(ap, fmt);
        vfprintf(f, fmt, ap);
        va_end(ap);
        qemu_log_unlock(f);
    }
}

static void __attribute__((__constructor__)) startup(void)
{
    qemu_mutex_init(&global_mutex);
}

static void rcu_close_file(RCUCloseFILE *r)
{
    fclose(r->fd);
    g_free(r);
}

__attribute__((weak)) int qemu_log_instr_global_switch(int log_flags)
{
    /* Real implementation in accel/tcg/log_instr.c. */
    return log_flags;
}

/**
 * valid_filename_template:
 *
 * Validate the filename template.  Require %d if per_thread, allow it
 * otherwise; require no other % within the template.
 */

typedef enum {
    vft_error,
    vft_stderr,
    vft_strdup,
    vft_pid_printf,
} ValidFilenameTemplateResult;

static ValidFilenameTemplateResult
valid_filename_template(const char *filename, bool per_thread, Error **errp)
{
    if (filename) {
        const char *pidstr = strstr(filename, "%");

        if (pidstr) {
            /* We only accept one %d, no other format strings */
            if (pidstr[1] != 'd' || strchr(pidstr + 2, '%')) {
                error_setg(errp, "Bad logfile template: %s", filename);
                return 0;
            }
            return per_thread ? vft_strdup : vft_pid_printf;
        }
    }
    if (per_thread) {
        error_setg(errp, "Filename template with '%%d' required for 'tid'");
        return vft_error;
    }
    return filename ? vft_strdup : vft_stderr;
}

/* enable or disable low levels log */
bool qemu_set_log_internal(const char *filename, bool changed_name,
                           int log_flags, Error **errp)
{
    bool need_to_open_file;
    bool daemonized;
    bool per_thread;
    FILE *logfile;

    QEMU_LOCK_GUARD(&global_mutex);
    logfile = global_file;

    /* The per-thread flag is immutable. */
    if (log_per_thread) {
        log_flags |= LOG_PER_THREAD;
    } else {
        if (global_filename) {
            log_flags &= ~LOG_PER_THREAD;
        }
    }

    per_thread = log_flags & LOG_PER_THREAD;

    if (changed_name) {
        char *newname = NULL;

        /*
         * Once threads start opening their own log files, we have no
         * easy mechanism to tell them all to close and re-open.
         * There seems little cause to do so either -- this option
         * will most often be used at user-only startup.
         */
        if (log_per_thread) {
            error_setg(errp, "Cannot change log filename after setting 'tid'");
            return false;
        }

        switch (valid_filename_template(filename, per_thread, errp)) {
        case vft_error:
            return false;
        case vft_stderr:
            break;
        case vft_strdup:
            newname = g_strdup(filename);
            break;
        case vft_pid_printf:
            newname = g_strdup_printf(filename, getpid());
            break;
        }

        g_free(global_filename);
        global_filename = newname;
        filename = newname;
    } else {
        filename = global_filename;
        if (per_thread &&
            valid_filename_template(filename, true, errp) == vft_error) {
            return false;
        }
    }

    /* Once the per-thread flag is set, it cannot be unset. */
    if (per_thread) {
        log_per_thread = true;
    }
    /* The flag itself is not relevant for need_to_open_file. */
    log_flags &= ~LOG_PER_THREAD;
#ifdef CONFIG_TRACE_LOG
    log_flags |= LOG_TRACE;
#endif
    qemu_loglevel = log_flags;

    daemonized = is_daemonized();
    need_to_open_file = false;
    if (!daemonized) {
        /*
         * If not daemonized we only log if qemu_loglevel is set, either to
         * stderr or to a file (if there is a filename).
         * If per-thread, open the file for each thread in qemu_log_trylock().
         */
        need_to_open_file = qemu_loglevel && !log_per_thread;
    } else {
        /*
         * If we are daemonized, we will only log if there is a filename.
         */
        need_to_open_file = filename != NULL;
    }

    if (logfile) {
        fflush(logfile);
        if (changed_name && logfile != stderr) {
            RCUCloseFILE *r = g_new0(RCUCloseFILE, 1);
            r->fd = logfile;
            qatomic_rcu_set(&global_file, NULL);
            call_rcu(r, rcu_close_file, rcu);
        }
        if (changed_name) {
            logfile = NULL;
        }
    }

    if (log_per_thread && daemonized) {
        logfile = thread_file;
    }

    if (!logfile && need_to_open_file) {
        if (filename) {
            if (log_per_thread) {
                logfile = qemu_log_trylock_with_err(errp);
                if (!logfile) {
                    return false;
                }
                qemu_log_unlock(logfile);
            } else {
                logfile = fopen(filename, "w");
                if (!logfile) {
                    error_setg_errno(errp, errno, "Error opening logfile %s",
                                     filename);
                    return false;
                }
            }
            /* In case we are a daemon redirect stderr to logfile */
            if (daemonized) {
                dup2(fileno(logfile), STDERR_FILENO);
                fclose(logfile);
                /*
                 * This will skip closing logfile in rcu_close_file()
                 * or qemu_log_thread_cleanup().
                 */
                logfile = stderr;
            }
        } else {
            /* Default to stderr if no log file specified */
            assert(!daemonized);
            logfile = stderr;
        }

        if (log_per_thread && daemonized) {
            thread_file = logfile;
        } else {
            qatomic_rcu_set(&global_file, logfile);
        }
    }
    return true;
}

bool qemu_set_log(int log_flags, Error **errp)
{
    log_flags = qemu_log_instr_global_switch(log_flags);
    return qemu_set_log_internal(NULL, false, log_flags, errp);
}

bool qemu_set_log_filename(const char *filename, Error **errp)
{
    return qemu_set_log_internal(filename, true, qemu_loglevel, errp);
}

bool qemu_set_log_filename_flags(const char *name, int flags, Error **errp)
{
    flags = qemu_log_instr_global_switch(flags);
    return qemu_set_log_internal(name, true, flags, errp);
}

#ifdef CONFIG_TCG_LOG_INSTR
qemu_simpoint_config_t qemu_simpoint_cfg;

/*
 * Used between SimPoint windows. Unlike qemu_set_log_filename_flags() this
 * does not run qemu_log_instr_global_switch(), which would put every CPU in
 * log level ALL. CPU_LOG_INSTR is set so the file is opened. A NULL
 * @filename closes the current file (if it is not stderr) and leaves the
 * log closed: qemu_log_trylock() returns NULL until the next switch.
 */
void qemu_log_switch_file(const char *filename, Error **errp)
{
    if (filename) {
        qemu_set_log_internal(filename, true, qemu_loglevel | CPU_LOG_INSTR,
                              errp);
        return;
    }

    QEMU_LOCK_GUARD(&global_mutex);
    if (global_file && global_file != stderr && !log_per_thread) {
        RCUCloseFILE *r = g_new0(RCUCloseFILE, 1);

        fflush(global_file);
        r->fd = global_file;
        qatomic_rcu_set(&global_file, NULL);
        call_rcu(r, rcu_close_file, rcu);
    }
    g_free(global_filename);
    global_filename = NULL;
}

static void simpoint_cfg_clear(void)
{
    qemu_simpoint_config_t *c = &qemu_simpoint_cfg;

    if (c->starts) {
        g_array_free(c->starts, TRUE);
        g_array_free(c->adjusted_starts, TRUE);
        g_array_free(c->ends, TRUE);
        c->starts = c->adjusted_starts = c->ends = NULL;
    }
    if (c->pcs) {
        g_array_free(c->pcs, TRUE);
        c->pcs = NULL;
    }
}

static void simpoint_cfg_new_windows(void)
{
    qemu_simpoint_config_t *c = &qemu_simpoint_cfg;

    c->starts = g_array_new(FALSE, TRUE, sizeof(uint64_t));
    c->adjusted_starts = g_array_new(FALSE, TRUE, sizeof(uint64_t));
    c->ends = g_array_new(FALSE, TRUE, sizeof(uint64_t));
}

static void simpoint_cfg_add_window(uint64_t start, uint64_t adjusted,
                                    uint64_t end)
{
    qemu_simpoint_config_t *c = &qemu_simpoint_cfg;

    g_array_append_val(c->starts, start);
    g_array_append_val(c->adjusted_starts, adjusted);
    g_array_append_val(c->ends, end);
}

static bool simpoint_skip_line(const char *line)
{
    return line[0] == '\0' || line[0] == '#';
}

/* format=pc: "PC COUNT" per line; window starts at the COUNT-th execution. */
static bool parse_pc_simpoints(gchar **lines, uint64_t warmup, Error **errp)
{
    qemu_simpoint_config_t *c = &qemu_simpoint_cfg;

    c->pcs = g_array_new(FALSE, TRUE, sizeof(simpoint_pc_entry_t));
    for (int i = 0; lines[i] != NULL; i++) {
        gchar *line = g_strstrip(lines[i]);
        simpoint_pc_entry_t entry;

        if (simpoint_skip_line(line)) {
            continue;
        }
        if (sscanf(line, "%" SCNx64 " %" SCNu64, &entry.pc,
                   &entry.execution_count) != 2) {
            error_setg(errp, "Invalid PC SimPoint line (want 'PC COUNT'): %s",
                       line);
            return false;
        }
        g_array_append_val(c->pcs, entry);
    }
    fprintf(stderr, "Loaded %u PC-based SimPoints\n", c->pcs->len);
    if (warmup > 0) {
        fprintf(stderr, "Warning: warmup is ignored for PC-based SimPoints\n");
    }
    return true;
}

/* format=interval: one interval number per line, strictly increasing. */
static bool parse_interval_simpoints(gchar **lines, uint64_t warmup,
                                     Error **errp)
{
    uint64_t interval = qemu_simpoint_cfg.interval;
    uint64_t prev_end = 0;
    bool first = true;
    uint64_t prev_num = 0;

    simpoint_cfg_new_windows();
    for (int i = 0; lines[i] != NULL; i++) {
        gchar *line = g_strstrip(lines[i]);
        uint64_t num, start, adjusted;

        if (simpoint_skip_line(line)) {
            continue;
        }
        if (sscanf(line, "%" SCNu64, &num) != 1) {
            error_setg(errp, "Invalid SimPoint line: %s", line);
            return false;
        }
        if (!first && num <= prev_num) {
            error_setg(errp, "SimPoints file must list intervals in strictly "
                       "increasing order (sort it, e.g. 'sort -n'): %s", line);
            return false;
        }
        start = num * interval;
        adjusted = start;
        if (warmup > 0) {
            /* Warmup never reaches back into the previous window. */
            uint64_t gap = start - prev_end;
            adjusted = warmup > gap ? prev_end : start - warmup;
        }
        simpoint_cfg_add_window(start, adjusted, start + interval);
        prev_end = start + interval;
        prev_num = num;
        first = false;
    }
    fprintf(stderr, "Loaded %u interval-based SimPoints\n",
            qemu_simpoint_cfg.starts->len);
    return true;
}

/*
 * format=range: "START END" per line (END exclusive), increasing and
 * non-overlapping. Used for windows mapped from another binary, whose starts
 * and lengths are not multiples of the interval.
 */
static bool parse_range_simpoints(gchar **lines, uint64_t warmup, Error **errp)
{
    uint64_t prev_end = 0;

    simpoint_cfg_new_windows();
    for (int i = 0; lines[i] != NULL; i++) {
        gchar *line = g_strstrip(lines[i]);
        uint64_t start, end, adjusted;

        if (simpoint_skip_line(line)) {
            continue;
        }
        if (sscanf(line, "%" SCNu64 " %" SCNu64, &start, &end) != 2 ||
            end <= start) {
            error_setg(errp, "Invalid range line (want 'START END', "
                       "END > START): %s", line);
            return false;
        }
        if (qemu_simpoint_cfg.starts->len && start < prev_end) {
            error_setg(errp, "Range windows must be increasing and "
                       "non-overlapping: %s", line);
            return false;
        }
        adjusted = start;
        if (warmup > 0) {
            uint64_t gap = start - prev_end;
            adjusted = warmup > gap ? prev_end : start - warmup;
        }
        simpoint_cfg_add_window(start, adjusted, end);
        prev_end = end;
    }
    fprintf(stderr, "Loaded %u range SimPoints\n",
            qemu_simpoint_cfg.starts->len);
    return true;
}

void qemu_set_simpoints(const char *arg, Error **errp)
{
    qemu_simpoint_config_t *c = &qemu_simpoint_cfg;
    g_auto(GStrv) args = g_strsplit(arg, ",", -1);
    g_autoptr(GError) err = NULL;
    g_autofree char *filename = NULL;
    g_autofree char *format = g_strdup("interval");
    g_autofree char *contents = NULL;
    g_autofree char *bbv_path = NULL;
    g_autofree char *bbv_key = NULL;
    g_auto(GStrv) lines = NULL;
    uint64_t interval = 1000000000;
    uint64_t warmup = 0;
    uint64_t start_pc = 0;
    bool process_filter = false;
    bool ok;

    for (int i = 0; args[i]; i++) {
        g_auto(GStrv) kv = g_strsplit(args[i], "=", 2);

        if (!kv[0] || !kv[0][0]) {
            continue;
        }
        if (!kv[1]) {
            error_setg(errp, "-simpoints: missing value for '%s'", kv[0]);
            return;
        }
        if (!strcmp(kv[0], "file")) {
            g_free(filename);
            filename = g_strdup(kv[1]);
        } else if (!strcmp(kv[0], "interval")) {
            if (qemu_strtou64(kv[1], NULL, 10, &interval) || interval == 0) {
                error_setg(errp, "-simpoints: invalid interval '%s'", kv[1]);
                return;
            }
        } else if (!strcmp(kv[0], "warmup")) {
            if (qemu_strtou64(kv[1], NULL, 10, &warmup)) {
                error_setg(errp, "-simpoints: invalid warmup '%s'", kv[1]);
                return;
            }
        } else if (!strcmp(kv[0], "format")) {
            if (strcmp(kv[1], "interval") && strcmp(kv[1], "pc") &&
                strcmp(kv[1], "range")) {
                error_setg(errp, "-simpoints: invalid format '%s' "
                           "(interval|pc|range)", kv[1]);
                return;
            }
            g_free(format);
            format = g_strdup(kv[1]);
        } else if (!strcmp(kv[0], "start_pc")) {
            if (qemu_strtou64(kv[1], NULL, 0, &start_pc)) {
                error_setg(errp, "-simpoints: invalid start_pc '%s'", kv[1]);
                return;
            }
        } else if (!strcmp(kv[0], "bbv")) {
            g_free(bbv_path);
            bbv_path = g_strdup(kv[1]);
        } else if (!strcmp(kv[0], "bbvkey")) {
            if (strcmp(kv[1], "start") && strcmp(kv[1], "end") &&
                strcmp(kv[1], "startend") && strcmp(kv[1], "all")) {
                error_setg(errp, "-simpoints: invalid bbvkey '%s' "
                           "(start|end|startend|all)", kv[1]);
                return;
            }
            g_free(bbv_key);
            bbv_key = g_strdup(kv[1]);
        } else if (!strcmp(kv[0], "filter")) {
            if (!strcmp(kv[1], "process")) {
                process_filter = true;
            } else if (!strcmp(kv[1], "none")) {
                process_filter = false;
            } else {
                error_setg(errp, "-simpoints: invalid filter '%s' "
                           "(process|none)", kv[1]);
                return;
            }
        } else {
            error_setg(errp, "-simpoints: unknown option '%s'", kv[0]);
            return;
        }
    }

    if (bbv_path && filename) {
        error_setg(errp, "-simpoints: bbv= (profiling) and file= (tracing) "
                   "are separate runs; give one of them");
        return;
    }
    if (!filename && !bbv_path) {
        error_setg(errp, "-simpoints: give file= or bbv=");
        return;
    }
    if (bbv_path && HOST_LONG_BITS != 64) {
        error_setg(errp, "-simpoints: bbv= needs a 64-bit host");
        return;
    }
    if (process_filter && start_pc == 0) {
        /*
         * The process is identified when it reaches start_pc. The SimPoint
         * start instruction is no substitute: qtrace issues it before exec,
         * and exec gives the process a new address space.
         */
        error_setg(errp, "-simpoints: filter=process needs start_pc");
        return;
    }
    if (filename &&
        !g_file_get_contents(filename, &contents, NULL, &err)) {
        error_setg(errp, "-simpoints: cannot read %s: %s", filename,
                   err->message);
        return;
    }

    simpoint_cfg_clear();
    c->interval = interval;
    c->start_pc = start_pc;
    c->process_filter = process_filter;
    g_free(c->bbv_path);
    c->bbv_path = NULL;
    g_free(c->bbv_key);
    c->bbv_key = g_steal_pointer(&bbv_key);

    if (process_filter) {
        fprintf(stderr, "SimPoint filter: only the process that reaches "
                "start_pc is counted and traced\n");
    }

    if (bbv_path) {
        /* No windows: count from start_pc and write one BBV per interval. */
        c->bbv_path = g_steal_pointer(&bbv_path);
        simpoint_cfg_new_windows();
        fprintf(stderr, "SimPoint BBV profiling: interval %" PRIu64
                ", output %s\n", interval, c->bbv_path);
        return;
    }

    lines = g_strsplit(contents, "\n", -1);
    if (!strcmp(format, "pc")) {
        ok = parse_pc_simpoints(lines, warmup, errp);
    } else if (!strcmp(format, "range")) {
        ok = parse_range_simpoints(lines, warmup, errp);
    } else {
        ok = parse_interval_simpoints(lines, warmup, errp);
    }
    if (!ok) {
        simpoint_cfg_clear();
        return;
    }
    if (start_pc != 0) {
        fprintf(stderr, "SimPoint counting starts at start_pc 0x%" PRIx64
                "\n", start_pc);
    }
}
#endif /* CONFIG_TCG_LOG_INSTR */

/* Returns true if addr is in our debug filter or no filter defined
 */
bool qemu_log_in_addr_range(uint64_t addr)
{
    if (debug_regions) {
        int i = 0;
        for (i = 0; i < debug_regions->len; i++) {
            Range *range = &g_array_index(debug_regions, Range, i);
            if (range_contains(range, addr)) {
                return true;
            }
        }
        return false;
    } else {
        return true;
    }
}


void qemu_set_dfilter_ranges(const char *filter_spec, Error **errp)
{
    gchar **ranges = g_strsplit(filter_spec, ",", 0);
    int i;

    if (debug_regions) {
        g_array_unref(debug_regions);
        debug_regions = NULL;
    }

    debug_regions = g_array_sized_new(FALSE, FALSE,
                                      sizeof(Range), g_strv_length(ranges));
    for (i = 0; ranges[i]; i++) {
        const char *r = ranges[i];
        const char *range_op, *r2, *e;
        uint64_t r1val, r2val, lob, upb;
        struct Range range;

        range_op = strstr(r, "-");
        r2 = range_op ? range_op + 1 : NULL;
        if (!range_op) {
            range_op = strstr(r, "+");
            r2 = range_op ? range_op + 1 : NULL;
        }
        if (!range_op) {
            range_op = strstr(r, "..");
            r2 = range_op ? range_op + 2 : NULL;
        }
        if (!range_op) {
            error_setg(errp, "Bad range specifier");
            goto out;
        }

        if (qemu_strtou64(r, &e, 0, &r1val)
            || e != range_op) {
            error_setg(errp, "Invalid number to the left of %.*s",
                       (int)(r2 - range_op), range_op);
            goto out;
        }
        if (qemu_strtou64(r2, NULL, 0, &r2val)) {
            error_setg(errp, "Invalid number to the right of %.*s",
                       (int)(r2 - range_op), range_op);
            goto out;
        }

        switch (*range_op) {
        case '+':
            lob = r1val;
            upb = r1val + r2val - 1;
            break;
        case '-':
            upb = r1val;
            lob = r1val - (r2val - 1);
            break;
        case '.':
            lob = r1val;
            upb = r2val;
            break;
        default:
            g_assert_not_reached();
        }
        if (lob > upb) {
            error_setg(errp, "Invalid range");
            goto out;
        }
        range_set_bounds(&range, lob, upb);
        g_array_append_val(debug_regions, range);
    }
out:
    g_strfreev(ranges);
}

/* clang-format off */
const QEMULogItem qemu_log_items[] = {
    { CPU_LOG_TB_OUT_ASM, "out_asm",
      "show generated host assembly code for each compiled TB" },
    { CPU_LOG_TB_IN_ASM, "in_asm",
      "show target assembly code for each compiled TB" },
    { CPU_LOG_TB_OP, "op",
      "show micro ops for each compiled TB" },
    { CPU_LOG_TB_OP_OPT, "op_opt",
      "show micro ops after optimization" },
    { CPU_LOG_TB_OP_IND, "op_ind",
      "show micro ops before indirect lowering" },
#ifdef CONFIG_PLUGIN
    { LOG_TB_OP_PLUGIN, "op_plugin",
      "show micro ops before plugin injection" },
#endif
    { CPU_LOG_INT, "int",
      "show interrupts/exceptions in short format" },
    { CPU_LOG_EXEC, "exec",
      "show trace before each executed TB (lots of logs)" },
    { CPU_LOG_INSTR, "instr",
      "CHERI only: show executed instructions and changed CPU state" },
    { CPU_LOG_INSTR_U, "uinstr",
      "CHERI only: show executed instructions and changed CPU state (user)" },
    { CPU_LOG_GUEST_DEBUG_MSG, "guest_debug",
      "CHERI only: Print guest debug messages" },
    { CPU_LOG_CHERI_BOUNDS, "bounds",
      "CHERI only: Log out-of-bounds capability creation" },
    { CPU_LOG_TB_CPU, "cpu",
      "show CPU registers before entering a TB (lots of logs)" },
    { CPU_LOG_TB_FPU, "fpu",
      "include FPU registers in the 'cpu' logging" },
    { CPU_LOG_MMU, "mmu",
      "log MMU-related activities" },
    { CPU_LOG_PCALL, "pcall",
      "x86 only: show protected mode far calls/returns/exceptions" },
    { CPU_LOG_RESET, "cpu_reset",
      "show CPU state before CPU resets" },
    { LOG_UNIMP, "unimp",
      "log unimplemented functionality" },
    { LOG_GUEST_ERROR, "guest_errors",
      "log when the guest OS does something invalid (eg accessing a\n"
      "non-existent register)" },
    { CPU_LOG_PAGE, "page",
      "dump pages at beginning of user mode emulation" },
    { CPU_LOG_TB_NOCHAIN, "nochain",
      "do not chain compiled TBs so that \"exec\" and \"cpu\" show\n"
      "complete traces" },
#ifdef CONFIG_PLUGIN
    { CPU_LOG_PLUGIN, "plugin", "output from TCG plugins"},
#endif
    { LOG_STRACE, "strace",
      "log every user-mode syscall, its input, and its result" },
    { LOG_PER_THREAD, "tid",
      "open a separate log file per thread; filename must contain '%d'" },
    { CPU_LOG_TB_VPU, "vpu",
      "include VPU registers in the 'cpu' logging" },
    { LOG_INVALID_MEM, "invalid_mem",
      "log invalid memory accesses" },
    { 0, NULL, NULL },
};
/* clang-format on */

/* takes a comma separated list of log masks. Return 0 if error. */
int qemu_str_to_log_mask(const char *str)
{
    const QEMULogItem *item;
    int mask = 0;
    char **parts = g_strsplit(str, ",", 0);
    char **tmp;

    for (tmp = parts; tmp && *tmp; tmp++) {
        if (g_str_equal(*tmp, "all")) {
            for (item = qemu_log_items; item->mask != 0; item++) {
                mask |= item->mask;
            }
#ifdef CONFIG_TRACE_LOG
        } else if (g_str_has_prefix(*tmp, "trace:") && (*tmp)[6] != '\0') {
            trace_enable_events((*tmp) + 6);
            mask |= LOG_TRACE;
#endif
        } else {
            for (item = qemu_log_items; item->mask != 0; item++) {
                if (g_str_equal(*tmp, item->name)) {
                    goto found;
                }
            }
            goto error;
        found:
            mask |= item->mask;
        }
    }

    g_strfreev(parts);
    return mask;

 error:
    g_strfreev(parts);
    return 0;
}

void qemu_print_log_usage(FILE *f)
{
    const QEMULogItem *item;
    fprintf(f, "Log items (comma separated):\n");
    for (item = qemu_log_items; item->mask != 0; item++) {
        fprintf(f, "%-15s %s\n", item->name, item->help);
    }
#ifdef CONFIG_TRACE_LOG
    fprintf(f, "trace:PATTERN   enable trace events\n");
    fprintf(f, "\nUse \"-d trace:help\" to get a list of trace events.\n\n");
#endif
}

#ifdef CONFIG_HAVE_RUST
ssize_t rust_fwrite(const void *ptr, size_t size, size_t nmemb, FILE *stream)
{
    /*
     * Same as fwrite, but return -errno because Rust libc does not provide
     * portable access to errno. :(
     */
    int ret = fwrite(ptr, size, nmemb, stream);
    return ret < 0 ? -errno : 0;
}
#endif
