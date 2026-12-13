// diagnostics/tool_probe.inl - tool probe: compute kernels and read-backs.
// Part of vrprobe.cpp, which includes the files of src/mod in order as one translation unit.
// ---------------------------------------------------------------------------
// Tool probe (diagnostics, v0.9.65): the game simulates the soil on the GPU (g_toolstep, apply_events, ...). To find a
// signal for "the bucket / blade touches the ground or an object" this records which compute kernels write which
// buffers, and the contents of small buffers the game reads back to the CPU (vrprobe_tool_trace.csv), to be matched
// against digging in a test drive.
// ---------------------------------------------------------------------------
struct ToolDl {
    SDL_GPUBuffer *buf;
    Uint32 srcOff, size, dstOff;
};

static std::unordered_map<void *, std::string> g_cpName;  // compute pipeline -> shader file name
static std::unordered_map<SDL_GPUTransferBuffer *, std::vector<ToolDl>> g_dlPend;
static std::unordered_map<void *, int> g_bufIdx;           // buffer -> short number for the trace
static std::unordered_map<int, std::string> g_bufWriters;  // number -> kernels that had it bound read-write
static std::unordered_map<int, unsigned> g_dlCount;        // number -> downloads
static std::unordered_map<int, Uint32> g_dlSize;
static std::unordered_map<int, double> g_dlLastRow;
static std::vector<SDL_GPUBuffer *> g_cpRW;  // read-write buffers of the open compute pass
static std::string g_cpSeq;                  // kernels of one frame (logged once in a vehicle)
static bool g_cpSeqWant = false;

static int toolBufIdx(void *b) {
    auto const it = g_bufIdx.find(b);
    if (it != g_bufIdx.end()) {
        return it->second;
    }
    const int n = static_cast<int>(g_bufIdx.size()) + 1;
    g_bufIdx[b] = n;
    return n;
}

static SDL_GPUComputePipeline *SDLCALL H_SDL_CreateGPUComputePipeline(SDL_GPUDevice *dev,
                                                                      const SDL_GPUComputePipelineCreateInfo *ci) {
    SDL_GPUComputePipeline *pl = g_real.SDL_CreateGPUComputePipeline(dev, ci);
    if (!pl || !ci || !ci->code || (ci->code_size == 0u)) {
        return pl;
    }
    static std::vector<std::pair<std::string, std::vector<unsigned char>>> files;
    static bool loaded = false;
    Lock const l;
    if (!loaded) {
        loaded = true;
        char dir[MAX_PATH];
        GetModuleFileNameA(nullptr, dir, MAX_PATH);
        if (char *sl = strrchr(dir, '\\')) {
            sl[1] = 0;
        }
        WIN32_FIND_DATAA fd;
        HANDLE fh = FindFirstFileA((std::string(dir) + "shaders\\*.dxil").c_str(), &fd);
        if (fh != INVALID_HANDLE_VALUE) {
            do {
                if (fd.nFileSizeLow == 0 || fd.nFileSizeLow > (1u << 22)) {
                    continue;
                }
                FILE *fp = fopen((std::string(dir) + "shaders\\" + fd.cFileName).c_str(), "rb");
                if (!fp) {
                    continue;
                }
                std::vector<unsigned char> v(fd.nFileSizeLow);
                if (fread(v.data(), 1, v.size(), fp) == v.size()) {
                    std::string n = fd.cFileName;
                    n.resize(n.size() - 5);
                    files.push_back({n, std::move(v)});
                }
                fclose(fp);
            } while (FindNextFileA(fh, &fd) != 0);
            FindClose(fh);
        }
    }
    std::string nm = "?";
    for (auto &f : files) {
        if (f.second.size() == ci->code_size && (memcmp(f.second.data(), ci->code, ci->code_size) == 0)) {
            nm = f.first;
            break;
        }
    }
    g_cpName[reinterpret_cast<void *>(pl)] = nm;
    logf("tool probe: compute pipeline %s (%u bytes, %u rw buffers, %u ro buffers, %u uniforms)", nm.c_str(),
         static_cast<unsigned>(ci->code_size), static_cast<unsigned>(ci->num_readwrite_storage_buffers),
         static_cast<unsigned>(ci->num_readonly_storage_buffers), static_cast<unsigned>(ci->num_uniform_buffers));
    return pl;
}

static SDL_GPUComputePass *SDLCALL H_SDL_BeginGPUComputePass(SDL_GPUCommandBuffer *cb,
                                                             const SDL_GPUStorageTextureReadWriteBinding *tx,
                                                             Uint32 ntx, const SDL_GPUStorageBufferReadWriteBinding *bf,
                                                             Uint32 nbf) {
    if (g_diag || g_ffbOn) {
        Lock const l;
        g_cpRW.clear();
        for (Uint32 i = 0; bf && i < nbf; i++) {
            g_cpRW.push_back(bf[i].buffer);
        }
    }
    return g_real.SDL_BeginGPUComputePass(cb, tx, ntx, bf, nbf);
}

static void SDLCALL H_SDL_BindGPUComputePipeline(SDL_GPUComputePass *p, SDL_GPUComputePipeline *pl) {
    if (g_diag || g_ffbOn) {
        Lock const l;
        auto const it = g_cpName.find(reinterpret_cast<void *>(pl));
        const std::string &nm = it != g_cpName.end() ? it->second : std::string("?");
        for (SDL_GPUBuffer *b : g_cpRW) {
            std::string &w = g_bufWriters[toolBufIdx(b)];
            if (w.find(nm) == std::string::npos && w.size() < 400) {
                if (!w.empty()) {
                    w += ',';
                }
                w += nm;
            }
        }
        if (g_cpSeqWant && g_cpSeq.size() < 3000) {
            g_cpSeq += ' ';
            g_cpSeq += nm;
        }
    }
    g_real.SDL_BindGPUComputePipeline(p, pl);
}

static void SDLCALL H_SDL_DownloadFromGPUBuffer(SDL_GPUCopyPass *cp, const SDL_GPUBufferRegion *src,
                                                const SDL_GPUTransferBufferLocation *dst) {
    if ((g_diag || g_ffbOn) && src && dst && dst->transfer_buffer) {
        Lock const l;
        auto &v = g_dlPend[dst->transfer_buffer];
        if (v.size() < 64) {
            v.push_back(ToolDl{src->buffer, src->offset, src->size, dst->offset});
        }
        const int k = toolBufIdx(src->buffer);
        g_dlCount[k]++;
        g_dlSize[k] = src->size;
    }
    g_real.SDL_DownloadFromGPUBuffer(cp, src, dst);
}

// Called from the transfer-buffer map hook (lock held): the game reads back a download, so its data is ready.
static void toolOnMap(SDL_GPUTransferBuffer *tb, const void *p) {
    auto const it = g_dlPend.find(tb);
    if (it == g_dlPend.end()) {
        return;
    }
    static FILE *f = nullptr;
    static unsigned rows = 0;
    const double now = qpcSeconds();
    for (const ToolDl &d : it->second) {
        if (d.size >= 49152) {  // tool force readback (v0.9.66 test): int3 + pad per entry in the first 49152 bytes,
                                // all zero while the tool is free
            const int k = toolBufIdx(d.buf);
            auto const w = g_bufWriters.find(k);
            if (w != g_bufWriters.end() && w->second.find("g_toolstep") != std::string::npos &&
                w->second.find("g_solve") != std::string::npos) {
                const uint32_t *u =
                    reinterpret_cast<const uint32_t *>(static_cast<const unsigned char *>(p) + d.dstOff);
                int n = 0;
                for (int i = 0; i < 3072; i++) {
                    if ((u[static_cast<std::size_t>(i) * 4] | u[static_cast<std::size_t>(i) * 4 + 1] |
                         u[static_cast<std::size_t>(i) * 4 + 2]) != 0u) {
                        n++;
                    }
                }
                g_toolSlots = static_cast<float>(n);
                g_toolT = now;
            }
        }
        if (!g_diag) {
            continue;
        }
        if (d.size > 4096) {  // big readbacks written by the tool kernel (tool / contact forces?): sparse dump, 10 a
                              // second per buffer
            const int k = toolBufIdx(d.buf);
            auto const w = g_bufWriters.find(k);
            if (w == g_bufWriters.end() || w->second.find("g_toolstep") == std::string::npos || d.size > (1u << 20)) {
                continue;
            }
            static FILE *ff = nullptr;
            static unsigned frows = 0;
            static std::unordered_map<int, double> lastF;
            if (now - lastF[k] < 0.1 || frows > 40000) {
                continue;
            }
            lastF[k] = now;
            if (!ff) {
                ff = fopen((std::string(g_dir) + "vrprobe_tool_force.csv").c_str(), "w");
                if (!ff) {
                    continue;
                }
                fprintf(
                    ff,
                    "t,frame,veh,in_veh,speed_kmh,buf,size,nonzero_words,word=value (first 200 nonzero 32-bit words; f = float, i = integer)\n");
            }
            const unsigned char *b = static_cast<const unsigned char *>(p) + d.dstOff;
            const unsigned nw = d.size / 4;
            unsigned nz = 0;
            for (unsigned i = 0; i < nw; i++) {
                uint32_t u = 0;
                memcpy(&u, b + static_cast<std::size_t>(i) * 4, 4);
                if (u != 0u) {
                    nz++;
                }
            }
            fprintf(ff, "%.3f,%llu,%d,%d,%.1f,%d,%u,%u", now, static_cast<unsigned long long>(g_frame), vehEffective(),
                    g_inVeh ? 1 : 0, g_liveSpeed, k, static_cast<unsigned>(d.size), nz);
            unsigned shown = 0;
            for (unsigned i = 0; i < nw && shown < 200; i++) {
                uint32_t u = 0;
                memcpy(&u, b + static_cast<std::size_t>(i) * 4, 4);
                if (u == 0u) {
                    continue;
                }
                float fv = NAN;
                int32_t iv = 0;
                memcpy(&fv, &u, 4);
                memcpy(&iv, &u, 4);
                if (iv > -1000000 && iv < 1000000 && std::fabs(fv) < 1e-30f) {
                    fprintf(ff, ",%u=i%d", i, iv);
                } else {
                    fprintf(ff, ",%u=f%.5g", i, fv);
                }
                shown++;
            }
            fprintf(ff, "\n");
            if ((++frows % 50) == 0) {
                fflush(ff);
            }
            continue;
        }
        if (d.size == 0 || rows > 300000) {
            continue;
        }
        const int k = toolBufIdx(d.buf);
        double &last = g_dlLastRow[k];
        if (now - last < 0.02) {
            continue;  // at most 50 rows a second per buffer
        }
        last = now;
        if (!f) {
            f = fopen((std::string(g_dir) + "vrprobe_tool_trace.csv").c_str(), "w");
            if (!f) {
                return;
            }
            fprintf(
                f,
                "t,frame,veh,in_veh,speed_kmh,buf,size,values (first 48 as float; ints shown as i:N when they look like integers)\n");
        }
        const unsigned char *b = static_cast<const unsigned char *>(p) + d.dstOff;
        fprintf(f, "%.3f,%llu,%d,%d,%.1f,%d,%u", now, static_cast<unsigned long long>(g_frame), vehEffective(),
                g_inVeh ? 1 : 0, g_liveSpeed, k, static_cast<unsigned>(d.size));
        const int n = static_cast<int>(d.size / 4) < 48 ? static_cast<int>(d.size / 4) : 48;
        for (int i = 0; i < n; i++) {
            float fv = NAN;
            int32_t iv = 0;
            memcpy(&fv, b + static_cast<std::size_t>(i) * 4, 4);
            memcpy(&iv, b + static_cast<std::size_t>(i) * 4, 4);
            const bool asInt = (iv != 0 && iv > -1000000 && iv < 1000000 && (std::fabs(fv) < 1e-30f));
            if (asInt) {
                fprintf(f, ",i:%d", iv);
            } else {
                fprintf(f, ",%.5g", fv);
            }
        }
        fprintf(f, "\n");
        if ((++rows % 200) == 0) {
            fflush(f);
        }
    }
    it->second.clear();
}

// Once every 20 s (lock held): which buffers are read back, how big, and which kernels wrote them.
static void toolSummary() {
    static ULONGLONG next = 0;
    const ULONGLONG now = GetTickCount64();
    if (!g_diag) {
        return;
    }
    if (g_inVeh && !g_cpSeqWant && g_cpSeq.empty()) {
        g_cpSeqWant = true;
    } else if (g_cpSeqWant) {
        g_cpSeqWant = false;
        logf("tool probe: compute kernels in one frame:%s", g_cpSeq.c_str());
    }
    if (now < next) {
        return;
    }
    next = now + 20000;  // (lock already held: called from endFrame)
    if (g_dlCount.empty()) {
        return;
    }
    logf("tool probe: buffers read back by the game (last 20 s):");
    for (auto const &c : g_dlCount) {
        logf("  buffer #%d: %u bytes, %u reads, written by %s", c.first, static_cast<unsigned>(g_dlSize[c.first]),
             c.second,
             (g_bufWriters.count(c.first) != 0u) ? g_bufWriters[c.first].c_str() : "(no compute kernel seen)");
    }
    g_dlCount.clear();
}

static void *SDLCALL H_SDL_MapGPUTransferBuffer(SDL_GPUDevice *dev, SDL_GPUTransferBuffer *tb, bool cycle) {
    void *p = g_real.SDL_MapGPUTransferBuffer(dev, tb, cycle);
    if (p) {
        Lock const l;
        g_tbPtr[tb] = p;
        toolOnMap(tb, p);
    }
    return p;
}

static void SDLCALL H_SDL_UnmapGPUTransferBuffer(SDL_GPUDevice *dev, SDL_GPUTransferBuffer *tb) {
    {
        Lock const l;
        auto const it = g_tbPtr.find(tb);
        if (it != g_tbPtr.end()) {
            auto const pt = g_tbPart.find(tb);
            if (pt != g_tbPart.end() && pt->second.hi > pt->second.lo && pt->second.hi - pt->second.lo <= (32u << 20)) {
                TbSpan &sp = pt->second;
                sp.snap.assign(static_cast<const unsigned char *>(it->second) + sp.lo,
                               static_cast<const unsigned char *>(it->second) + sp.hi);
                sp.snapLo = sp.lo;
                sp.snapOk = true;
            }
            g_tbPtr.erase(it);
        }
    }
    g_real.SDL_UnmapGPUTransferBuffer(dev, tb);
}

static void SDLCALL H_SDL_UploadToGPUBuffer(SDL_GPUCopyPass *cp, const SDL_GPUTransferBufferLocation *src,
                                            const SDL_GPUBufferRegion *dst, bool cycle) {
    PartBuf *pb = nullptr;
    if (src && dst && src->transfer_buffer) {
        Lock const l;
        pb = partBufFind(dst->buffer);
    }
    if (pb) {
        Lock const l;
        TbSpan &sp = g_tbPart[src->transfer_buffer];
        const Uint32 lo = src->offset;
        const Uint32 hi = src->offset + dst->size;
        if (sp.snapOk && lo >= sp.snapLo && hi <= sp.snapLo + static_cast<Uint32>(sp.snap.size()) &&
            (dst->offset % 96) == 0 && (dst->size % 96) == 0) {
            const size_t first = dst->offset / 96;
            const size_t cnt = dst->size / 96;
            if (pb->frame != g_frame) {
                pb->rows.clear();
                pb->frame = g_frame;
            }
            if (pb->rows.size() < (first + cnt) * 24) {
                pb->rows.resize((first + cnt) * 24, 0.0f);
            }
            memcpy(&pb->rows[first * 24], &sp.snap[lo - sp.snapLo], dst->size);
        }
        if (lo < sp.lo) {
            sp.lo = lo;  // remembered for the next unmap of this transfer buffer
        }
        if (hi > sp.hi) {
            sp.hi = hi;
        }
    }
    g_real.SDL_UploadToGPUBuffer(cp, src, dst, cycle);
}
