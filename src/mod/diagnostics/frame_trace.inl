// diagnostics/frame_trace.inl - one-frame trace (F9): what the uniform pushes look like.
// Part of vrprobe.cpp, which includes the files of src/mod in order as one translation unit.
// ---------------------------------------------------------------------------
// Matrix heuristics. m[] is the raw memory order of 16 floats.
// ---------------------------------------------------------------------------

// Returns a description, or nullptr if m does not look like a camera matrix.
static const char *classify(const float *m, char *extra, size_t extraSize) {
    for (int i = 0; i < 16; i++) {
        if (!std::isfinite(m[i]) || std::fabs(m[i]) > 1e7f) {
            return nullptr;
        }
    }

    extra[0] = 0;

    // Perspective: one of the w-row/col entries is +-1 (or +-near-ish), m[15]==0.
    const bool persA = nearf(std::fabs(m[14]), 1.0f) && nearf(m[15], 0) && nearf(m[12], 0) && nearf(m[13], 0);
    const bool persB = nearf(std::fabs(m[11]), 1.0f) && nearf(m[15], 0) && nearf(m[3], 0) && nearf(m[7], 0);
    if ((persA || persB) && std::fabs(m[5]) > 1e-4f && std::fabs(m[0]) > 1e-4f) {
        const float fovY = 2.0f * std::atan(1.0f / std::fabs(m[5])) * 57.2957795f;
        const float aspect = std::fabs(m[5] / m[0]);
        snprintf(extra, extraSize, "fovY=%.1fdeg aspect=%.3f wsign=%+.0f", fovY, aspect, persA ? m[14] : m[11]);
        return persA ? "PERSPECTIVE(w-term at m[14], mem=row-major/col-vector)"
                     : "PERSPECTIVE(w-term at m[11], mem=col-major/row-vector)";
    }

    // Rigid transform (view or model): orthonormal 3x3 rows.
    const float *r0 = m;
    const float *r1 = m + 4;
    const float *r2 = m + 8;
    auto const len = [](const float *v) {
        return std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    };
    auto const dot = [](const float *a, const float *b) {
        return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
    };
    if (nearf(len(r0), 1, 0.02f) && nearf(len(r1), 1, 0.02f) && nearf(len(r2), 1, 0.02f) &&
        std::fabs(dot(r0, r1)) < 0.02f && std::fabs(dot(r0, r2)) < 0.02f && std::fabs(dot(r1, r2)) < 0.02f) {
        const bool transRow = nearf(m[3], 0) && nearf(m[7], 0) && nearf(m[11], 0) && nearf(m[15], 1);
        const bool transCol = nearf(m[12], 0) && nearf(m[13], 0) && nearf(m[14], 0) && nearf(m[15], 1);
        if (transRow) {
            snprintf(extra, extraSize, "t=(%.3f %.3f %.3f)", m[12], m[13], m[14]);
            return "RIGID(translation at m[12..14])";
        }
        if (transCol) {
            snprintf(extra, extraSize, "t=(%.3f %.3f %.3f)", m[3], m[7], m[11]);
            return "RIGID(translation at m[3,7,11])";
        }
    }
    return nullptr;
}

static void dumpMat(FILE *f, const float *m) {
    for (std::size_t r = 0; r < 4; r++) {
        fprintf(f, "      %10.4f %10.4f %10.4f %10.4f\n", m[r * 4], m[r * 4 + 1], m[r * 4 + 2], m[r * 4 + 3]);
    }
}

static std::unordered_map<uint64_t, int> g_dumpCount;  // reset per trace

static void dumpRaw(const void *data, Uint32 len) {
    if (!g_trace) {
        return;
    }
    const float *f = static_cast<const float *>(data);
    const Uint32 *u = static_cast<const Uint32 *>(data);
    const Uint32 words = len / 4;
    for (Uint32 i = 0; i + 4 <= words; i += 4) {
        fprintf(g_trace, "    [%4u] %12.5g %12.5g %12.5g %12.5g | %08x %08x %08x %08x\n", i * 4, f[i], f[i + 1],
                f[i + 2], f[i + 3], u[i], u[i + 1], u[i + 2], u[i + 3]);
        g_traceBytes += 120;
    }
    if ((words % 4) != 0u) {  // tail
        for (Uint32 i = words & ~3u; i < words; i++) {
            fprintf(g_trace, "    [%4u] %12.5g | %08x\n", i * 4, f[i], u[i]);
        }
    }
}

static void scanUniform(const char *stage, void *cmd, Uint32 slot, const void *data, Uint32 len) {
    char sig[64];
    snprintf(sig, sizeof sig, "%s slot=%u len=%u", stage, slot, len);
    g_uniformSigs[sig]++;

    auto const it = g_cmd.find(cmd);
    PassRec *pr = (it != g_cmd.end() && it->second.curPass >= 0) ? &g_passes[it->second.curPass] : nullptr;

    if (traceOn()) {
        tracef("  PUSH %s", sig);
        const uint64_t k =
            hash64(sig, strlen(sig)) ^ static_cast<uint64_t>(pr ? pr->index + 1 : 0) * 0x9E3779B97F4A7C15ull;
        if (g_dumpCount[k]++ < 2) {
            dumpRaw(data, len);  // first 2 pushes of each kind per pass, raw
        }
    }

    if (len < 256) {
        return;  // per-draw / small blocks: no matrix guessing, raw dump above is enough
    }
    const unsigned char *bytes = static_cast<const unsigned char *>(data);
    for (Uint32 off = 0; off + 64 <= len; off += 16) {
        float m[16];
        memcpy(m, bytes + off, 64);
        char extra[96];
        const char *cls = classify(m, extra, sizeof extra);
        if (!cls) {
            continue;
        }
        if (pr) {
            pr->matrices++;
        }

        if (traceOn()) {
            tracef("    @+%u: %s %s", off, cls, extra);
            if (g_trace) {
                dumpMat(g_trace, m);
                g_traceBytes += 200;
            }
        }

        uint64_t const key = hash64(m, 64) ^ (static_cast<uint64_t>(slot) << 56) ^ (static_cast<uint64_t>(off) << 40);
        if (g_seenMats.size() < 200000 && g_seenMats.insert(key).second && g_candLogged < 300) {
            g_candLogged++;
            logf("[frame %llu] CANDIDATE %s slot=%u offset=%u pass=%d : %s %s",
                 static_cast<unsigned long long>(g_frame), stage, slot, off, pr ? pr->index : -1, cls, extra);
            if (g_log) {
                dumpMat(g_log, m);
                fflush(g_log);
            }
        }
    }
}
