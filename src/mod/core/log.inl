// core/log.inl - the lock and the log.
// Part of vrprobe.cpp, which includes the files of src/mod in order as one translation unit.
// ---------------------------------------------------------------------------
// Logging
// ---------------------------------------------------------------------------
static SRWLOCK g_lock = SRWLOCK_INIT;

struct Lock {
    Lock() {
        AcquireSRWLockExclusive(&g_lock);
    }

    ~Lock() {
        ReleaseSRWLockExclusive(&g_lock);
    }
};

static char g_dir[MAX_PATH];
static FILE *g_log = nullptr;
static FILE *g_trace = nullptr;
static size_t g_traceBytes = 0;

static void logf(const char *fmt, ...) {
    if (!g_log) {
        return;
    }
    va_list ap = nullptr;
    va_start(ap, fmt);
    vfprintf(g_log, fmt, ap);
    va_end(ap);
    fputc('\n', g_log);
    fflush(g_log);
}

static void tracef(const char *fmt, ...) {
    if (!g_trace || g_traceBytes > (40u << 20)) {
        return;
    }
    va_list ap = nullptr;
    va_start(ap, fmt);
    int const n = vfprintf(g_trace, fmt, ap);
    va_end(ap);
    fputc('\n', g_trace);
    if (n > 0) {
        g_traceBytes += static_cast<size_t>(n) + 1;
    }
}
