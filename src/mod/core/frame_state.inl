// core/frame_state.inl - per-frame render pass and command buffer state.
// Part of vrprobe.cpp, which includes the files of src/mod in order as one translation unit.
// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------
struct TexInfo {
    Uint32 w, h, layers, levels, usage, samples;
    int fmt, type;
};

struct PassRec {
    void *cmd = nullptr;
    int index = 0;
    bool swapTarget = false;
    bool hasDepth = false;
    Uint32 ncolor = 0;
    Uint32 w = 0, h = 0;
    int fmt = 0, depthFmt = 0, loadOp = 0;
    unsigned draws = 0, pipelineBinds = 0, matrices = 0;
    float vp[4] = {0, 0, 0, 0};
    bool vpSet = false;
};

struct CmdState {
    int curPass = -1;  // index into g_passes
    void *pipeline = nullptr;
    bool acquiredSwap = false;
    int recIdx = -1;                        // index into g_replay while a recorded pass is open on this command buffer
    std::vector<unsigned char> last[2][4];  // last pushed uniform data per stage (0 vertex, 1 fragment) and slot
    bool waterOn = false;                   // a water pipeline is bound and its fragment camera block starts at the eye
};

static std::unordered_map<void *, TexInfo> g_tex;
static std::unordered_map<void *, CmdState> g_cmd;
static std::unordered_map<void *, int> g_passByPtr;              // SDL_GPURenderPass* -> g_passes index
static std::vector<PassRec> g_passes;                            // this frame
static std::unordered_map<std::string, unsigned> g_uniformSigs;  // this frame
static std::unordered_set<uint64_t> g_seenMats;

static void *g_swapTex = nullptr;
static Uint32 g_swapW = 0, g_swapH = 0;
static Uint64 g_frame = 0;
static bool g_traceNext = false, g_tracing = false;
static int g_traceCount = 0;
static unsigned g_texLogged = 0, g_candLogged = 0;
static bool g_f9Down = false;

static bool traceOn() {
    return g_tracing && (g_trace != nullptr);
}
