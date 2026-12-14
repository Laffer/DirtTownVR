// ui/panel_input.inl - keyboard input for the VR menu and the hotkeys.
// Part of vrprobe.cpp, which includes the files of src/mod in order as one translation unit.
static void panelKeys() {
    {  // Shift + the physical key left of "1" (tilde on US layouts, section sign on Finnish): dump the eye images for
       // the log
        const int vk = static_cast<int>(MapVirtualKeyW(0x29, MAPVK_VSC_TO_VK_EX));
        const bool shift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
        if ((vk != 0) && keyEdge(vk, g_dumpKeyState) && shift) {
            g_dumpReq = true;
        }
        if ((vk != 0) && shift && vk == g_keyFp) {
            g_keyFpState = true;  // the same key is the default first-person key: do not toggle it with Shift held
        }
    }
    if ((g_keyFp != 0) && !g_rebind && keyEdge(g_keyFp, g_keyFpState)) {
        g_fpOn = !g_fpOn;
        g_panelDirty = true;
        logf("first person on foot: %s", g_fpOn ? "ON" : "OFF");
    }
    if ((g_keyMouseBlk != 0) && !g_rebind && keyEdge(g_keyMouseBlk, g_keyMouseBlkState)) {
        g_mouseBlock = !g_mouseBlock;
        logf("mouse motion block: %s (key)", g_mouseBlock ? "ON" : "OFF");
    }
    {  // v0.9.99: music player keys (work in VR and flat); autoplay starts the player with the first frame
        static bool once = false;
        if (!once) {
            once = true;
            if (g_musAutoplay) {
                musicEnsure();
            }
        }
        for (int m = 0; m < 5; m++) {
            if ((g_keyMus[m] != 0) && !g_rebind && keyEdge(g_keyMus[m], g_keyMusState[m])) {
                logf("music: key %s", kMusKeyName[m]);
                musicCmd(m);
                g_panelDirty = true;
            }
        }
    }
    const bool panelEdge = (g_keyPanel != 0) && keyEdge(g_keyPanel, g_keyPanelState) && !g_rebind;
    if (panelEdge && g_flat) {
        g_flatReq = false;  // flat mode: the VR menu key returns to VR (the menu is only shown in the headset)
        logf("flat mode: off requested (VR menu key)");
    } else if (panelEdge) {
        g_panelOpen = !g_panelOpen;
        g_panelDirty = true;
        if (!g_panelOpen) {
            saveSettings();
            logf("settings saved");
        }
    }
    if (g_rebind) {
        for (int k = 8; k < 255; k++) {
            if (k == VK_LBUTTON || k == VK_RBUTTON || k == VK_MBUTTON || k == VK_XBUTTON1 || k == VK_XBUTTON2) {
                continue;
            }
            const bool d = (GetAsyncKeyState(k) & 0x8000) != 0;
            if (d && !g_rbHeld[k]) {
                const bool musKey = g_rebindPtr >= g_keyMus && g_rebindPtr < g_keyMus + 5;
                if (k == VK_BACK && musKey) {
                    *g_rebindPtr = 0;
                    logf("key %s cleared", keyName(g_rebindPtr));
                }  // music keys may be left unbound
                else if (k != VK_ESCAPE && g_rebindPtr) {
                    *g_rebindPtr = k;
                    logf("key %s -> %s", keyName(g_rebindPtr), vkToText(k).c_str());
                }
                g_rebind = false;
                g_panelDirty = true;
                break;
            }
            g_rbHeld[k] = d;
        }
        return;
    }
    if (!g_panelOpen) {
        g_mcClick = 0;
        g_mcWheel = 0;
    }
    if (g_panelOpen && ((g_mcClick != 0) || (g_mcWheel != 0))) {
        const int click = g_mcClick;
        const int wheel = g_mcWheel;
        bool wheelUsed = false;
        g_mcClick = 0;
        g_mcWheel = 0;
        const PanelHit *h = nullptr;
        for (size_t i = g_panelHits.size(); i-- > 0;) {
            const PanelHit &c = g_panelHits[i];
            if (g_mcx >= c.x0 && g_mcx <= c.x1 && g_mcy >= c.y0 && g_mcy <= c.y1) {
                h = &c;
                break;
            }
        }
        if (h) {
            const int hk = h->kind;
            const int ha = h->a;
            if (click != 0) {
                if (hk == 0) {
                    g_panelSelTab[g_panelTab] = g_panelSel;
                    g_panelTab = ha;
                    const int cap = tabCount(g_panelTab) - 1;
                    g_panelSel = g_panelSelTab[g_panelTab] < cap ? g_panelSelTab[g_panelTab] : cap;
                } else if (ha >= 0 && ha < tabCount(g_panelTab)) {
                    g_panelSel = ha;
                    const int id = TAB_ITEMS[g_panelTab][ha];
                    if (hk == 2) {
                        panelAdjust(id, -1);
                    } else if (hk == 3) {
                        panelAdjust(id, +1);
                    } else if (hk == 4) {
                        panelAction(id);
                    } else if (hk == 5) {
                        char n1[96];
                        char v1[96];
                        char n2[96];
                        char v2[96];
                        panelItem(id, n1, sizeof n1, v1, sizeof v1);
                        panelAction(id);
                        panelItem(id, n2, sizeof n2, v2, sizeof v2);
                        if (strcmp(v1, v2) == 0) {
                            panelAdjust(id, +1);
                        }
                    }
                }
                g_panelDirty = true;
            } else if ((wheel != 0) && (h->kind == 2 || h->kind == 3 || h->kind == 5 ||
                                        h->kind == 6)) {  // wheel over a value control: change it
                const int row = h->a;
                if (row >= 0 && row < tabCount(g_panelTab)) {
                    const int id = TAB_ITEMS[g_panelTab][row];
                    if (rowAdjustable(id)) {
                        g_panelSel = row;
                        panelAdjust(id, wheel > 0 ? 1 : -1);
                        g_panelDirty = true;
                        wheelUsed = true;
                    }
                }
            }
        }
        if ((wheel != 0) &&
            !wheelUsed) {  // v0.9.98: elsewhere the wheel scrolls the list, if it does not fit on one page
            const int n = tabCount(g_panelTab);
            const int maxScr = n - g_panelVis;
            if (maxScr > 0) {
                int &scr = g_panelScroll[g_panelTab];
                scr = (std::min)((std::max)(scr - wheel, 0), maxScr);
                g_panelDirty = true;
            }
        }
    }
    if (!g_panelOpen) {
        return;
    }
    const bool k1 = keyRep(VK_NUMPAD7);
    const bool k3 = keyRep(VK_NUMPAD9);
    if (k1 || k3) {
        const int dir = k3 ? 1 : -1;
        g_panelSelTab[g_panelTab] = g_panelSel;
        g_panelTab = (g_panelTab + NTAB + dir) % NTAB;
        {
            const int cap = tabCount(g_panelTab) - 1;
            g_panelSel = g_panelSelTab[g_panelTab] < cap ? g_panelSelTab[g_panelTab] : cap;
        }
        g_panelDirty = true;
    }
    {
        const int n = tabCount(g_panelTab);
        if (keyRep(VK_NUMPAD8)) {
            g_panelSel = (g_panelSel + n - 1) % n;
            g_panelDirty = true;
        }
        if (keyRep(VK_NUMPAD2)) {
            g_panelSel = (g_panelSel + 1) % n;
            g_panelDirty = true;
        }
    }
    if (keyRep(VK_NUMPAD4)) {
        panelAdjust(panelCurItem(), -1);
    }
    if (keyRep(VK_NUMPAD6)) {
        panelAdjust(panelCurItem(), +1);
    }
    {
        static bool k5 = false;
        if (keyEdge(VK_NUMPAD5, k5)) {
            panelAction(panelCurItem());
        }
    }
    if (g_frame % 45 == 0 ||
        (g_panelOpen && (g_panelTab == 4 || g_panelTab == 5 || g_panelTab == 6 || g_panelTab == 10) &&
         g_frame % 6 == 0)) {
        g_panelDirty = true;  // live stats
    }
}
