// cockpit/cab_lock_in.inl - cockpit lock: finding the cab when no part is tracked yet (cabLockIn), and taking it as
// reference. Part of vrprobe.cpp, which includes the files of src/mod in order as one translation unit.

// Diagnostics: the orientation groups among the near parts (heading, count, nearness, nearest / mean distance).
static void cabLogGroups(int n, unsigned nAniso) {
    static int nDump = 0;
    if (nDump < 6 && n > 0) {
        nDump++;
        static bool done[kLabMax];
        for (int i = 0; i < n; i++) {
            done[i] = false;
        }
        char b[900];
        int o = 0;
        int k = 0;
        for (int i = 0; i < n && k < 8; i++) {
            if (done[i]) {
                continue;
            }
            int cnt = 0;
            float w = 0.0f;
            float dmin = 1e9f;
            float dsum = 0.0f;
            for (int j = 0; j < n; j++) {
                if (!done[j] && matAngle(g_labC[i].R, g_labC[j].R) < 0.026f) {
                    done[j] = true;
                    cnt++;
                    const float *t = g_labC[j].t;
                    const float d = std::sqrt(t[0] * t[0] + t[1] * t[1] + t[2] * t[2]);
                    w += 1.0f / ((0.3f + d) * (0.3f + d));
                    dmin = std::fmin(dmin, d);
                    dsum += d;
                }
            }
            if (cnt < 2) {
                continue;
            }
            o += snprintf(b + o, sizeof b - o, " [heading %.0f, %d parts, weight %.1f, %.2f..%.2f m]",
                          std::atan2(g_labC[i].R[6], g_labC[i].R[0]) * 57.2958f, cnt, w, dmin,
                          dsum / static_cast<float>(cnt));
            k++;
        }
        b[o] = 0;
        logf("cab lock: %d near parts (%u scaled per axis), orientation groups:%s", n, nAniso, b);
    }
}

// The orientation group that surrounds the eye is the cab: each part counts 1 / (0.3 m + its distance)^2, not 1.
// Counting parts picked the largest group, which in an excavator is the undercarriage (track frame, rollers, links):
// unless the upper body happened to face along the tracks at lock-in, no cab part was ever a member and the view
// followed the tracks. Returns the candidate to take as the reference part, or -1.
static int cabLockIn(int n, unsigned nAniso) {
    int pick = -1;
    int bestCnt = 0;
    int bi = -1;
    float bestW = 0.0f;
    for (int i = 0; i < n; i++) {
        int cnt = 0;
        float w = 0.0f;
        for (int j = 0; j < n; j++) {
            if (matAngle(g_labC[i].R, g_labC[j].R) < 0.026f) {
                cnt++;
                const float *t = g_labC[j].t;
                const float q = 0.3f + std::sqrt(t[0] * t[0] + t[1] * t[1] + t[2] * t[2]);
                w += 1.0f / (q * q);
            }
        }
        if (cnt >= 5 && w > bestW) {
            bestW = w;
            bestCnt = cnt;
            bi = i;
        }
    }
    cabLogGroups(n, nAniso);
    if (bi >= 0 && bestCnt >= 5) {  // the dominant orientation among the near rigid parts is the vehicle's; take the
                                    // member closest to 1 m
        float bd = 1e9f;
        for (int j = 0; j < n; j++) {
            if (matAngle(g_labC[bi].R, g_labC[j].R) >= 0.026f) {
                continue;
            }
            const float d = std::fabs(std::sqrt(g_labC[j].t[0] * g_labC[j].t[0] + g_labC[j].t[1] * g_labC[j].t[1] +
                                                g_labC[j].t[2] * g_labC[j].t[2]) -
                                      1.0f);
            if (d < bd) {
                bd = d;
                pick = j;
            }
        }
        if (pick >= 0) {
            logf(
                "cab lock: reference part found (%d near rigid draws share its orientation, nearness weight %.1f, distance %.2f m, heading %.0f deg)",
                bestCnt, bestW,
                std::sqrt(g_labC[pick].t[0] * g_labC[pick].t[0] + g_labC[pick].t[1] * g_labC[pick].t[1] +
                          g_labC[pick].t[2] * g_labC[pick].t[2]),
                std::atan2(g_labC[pick].R[6], g_labC[pick].R[0]) * 57.2958f);
        }
    }
    return pick;
}

// A newly found reference part: its frame becomes the cab frame (cur); every part sharing its orientation is a member.
static void cabNewReference(int n, int pick, RefPose &cur) {
    g_cabRefGen++;
    memcpy(cur.R, g_labC[pick].R, sizeof cur.R);
    memcpy(cur.t, g_labC[pick].t, sizeof cur.t);
    cur.l = g_labC[pick].l;
    g_memN = 0;
    // Nearest parts first: the cab surrounds the eye. In the game's own order the undercarriage comes first, and an
    // excavator's 48 members were all track-frame parts, so the lock could only ever follow the tracks.
    static int ord[kLabMax];
    for (int i = 0; i < n; i++) {
        ord[i] = i;
    }
    auto dist2 = [](const LabCand &c) {
        return c.t[0] * c.t[0] + c.t[1] * c.t[1] + c.t[2] * c.t[2];
    };
    std::sort(ord, ord + n, [&](int x, int y) { return dist2(g_labC[x]) < dist2(g_labC[y]); });
    for (int oi = 0; oi < n && g_memN < 48; oi++) {
        const int i = ord[oi];
        const LabCand &c = g_labC[i];
        if (matAngle(c.R, cur.R) >= 0.026f) {
            continue;
        }
        const float d[3] = {c.t[0] - cur.t[0], c.t[1] - cur.t[1], c.t[2] - cur.t[2]};
        CabMember &mb = g_mem[g_memN++];
        mb.bad = 0.0f;
        mb.seen = 0;
        mb.off = false;
        mb.relFrame = 0;
        for (int k = 0; k < 3; k++) {
            mb.o[k] = cur.R[0 * 3 + k] * d[0] + cur.R[1 * 3 + k] * d[1] + cur.R[2 * 3 + k] * d[2];
        }
        mb.l = c.l;
        {
            float Rt[9];
            m3tr(cur.R, Rt);
            m3mul(Rt, c.R, mb.Rm);
        }
    }
}
