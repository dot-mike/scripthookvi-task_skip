// Offers to skip a safehouse chore. On D-pad Down it aborts the chore's anim scene so the task ends at once.
#include <shvi/natives_full.hpp>
#include <shvi/shvi.hpp>

#include <MinHook.h>
#include <windows.h>
#include <xinput.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>

namespace {

// What the player sees.
constexpr char kPromptText[] = "Skip this task?~n~~INPUT_SCRIPT_PAD_DOWN~ Skip   ~INPUT_SCRIPT_PAD_UP~ Play it";
constexpr char kSkippedText[] = "Task skipped";
constexpr std::int32_t kKeepShowing = -1;
constexpr std::int32_t kSubtitleMs = 3000;

// Supported game build (PE timestamp 1794606036).
constexpr std::uint32_t kPeStamp = 0x6AF783D4;

// Native handlers: PAD::_GET_INPUT_ACTION_FOR_SCRIPT, with the input context the hold prompt asks for, and
// ENTITY::FREEZE_ENTITY_POSITION.
constexpr std::uintptr_t kGetInputActionRva = 0x04BCB110;
constexpr std::uint32_t kInputContextRt = 0x07B8BEAF;
constexpr std::uintptr_t kFreezeEntityPositionRva = 0x03C08A00;

// Script thread lookup through the title's TLS.
constexpr std::uintptr_t kScopeLeaveRva = 0x65FD0;
constexpr std::uintptr_t kScopeLeaveGsRead = 10;
constexpr std::uintptr_t kTlsScriptThread = 0x1478;
constexpr std::uintptr_t kThreadFrame = 0x48;
constexpr std::uintptr_t kFramePc = 0x00;
constexpr std::uintptr_t kFrameProgram = 0x08;
constexpr std::uintptr_t kFrameArgs = 0x10;
constexpr std::uintptr_t kProgramNameHash = 0x10;
constexpr std::uintptr_t kProgramCode = 0xE8;

// Scripted-interaction flag in the statics of program 5b5eeffe.
constexpr std::uintptr_t kThreadArrayRva = 0x9DF7858;
constexpr std::uintptr_t kThreadCountRva = 0x9DF7860;
constexpr std::uintptr_t kPoolThreadProgram = 0x270;
constexpr std::uintptr_t kPoolThreadStatics = 0x2C0;
constexpr std::uint32_t kFlagProgram = 0x5B5EEFFE;
constexpr std::uintptr_t kTaskFlag = 0x3180;

// Script objects: the type id in the runtime type descriptor. Script arrays: element count, then the elements
// from +0x28.
constexpr std::uintptr_t kTypeId = 0x1C;
constexpr std::size_t kArrayCount = 0x08;
constexpr std::size_t kArrayData = 0x28;

// Script program 08d17348 and its per-frame hold prompt update.
constexpr std::uint32_t kSharedLibrary = 0x08D17348;
constexpr std::uintptr_t kHoldPromptStart = 0x3A37C0;
constexpr std::uintptr_t kHoldPromptEnd = 0x3A3B26;

// (self, {kind, name}): for this kind it runs scene.SetBool(name, true).
constexpr std::uint32_t kSceneBoolHandler = 0x55EB1F;
constexpr std::uint64_t kSceneBoolKind = 0x385A2B02;
constexpr std::uint64_t kBoolSkip = 0x89116EAE;  // b_skip

// (self, unused): scene.Abort(1, 0, 0), then a script camera when self+0x888 > 0. The stand-in object holds the
// fields it reads.
constexpr std::uint32_t kSceneAbortCallback = 0x2BFA6C;
constexpr std::size_t kObjScene = 0x770;
constexpr std::size_t kObjCamera = 0x888;
constexpr std::size_t kStandInSize = 0x900;

// Chore classes in "shared" the skip covers besides drywall and paint: T_2C6C, railing, steps and roof.
constexpr std::uint32_t kPlainChoreClasses[] = {0x2C6C, 0x3365, 0x489B, 0x4961};

// Paint chore class, its methods (self) that show the painted wall with the colour flow flag and remove the
// roller decals, and its wall entities for the chosen colour, set once a colour is picked.
constexpr std::uint32_t kPaintClass = 0x4000;
constexpr std::uint32_t kPaintShowWall = 0x3395A0;
constexpr std::uint32_t kPaintRemoveDecals = 0x339780;
constexpr std::size_t kPaintWallEntities = 0x9C0;

// Railing chore class, and its method (self) that freezes the new planks where the scene left them.
constexpr std::uint32_t kRailingClass = 0x3365;
constexpr std::uint32_t kRailingFreeze = 0x28C0D4;
// Low half of the nail gun's 64-bit model key (prop_am_tool_nailgun_01a).
constexpr std::uint32_t kNailGunModel = 0x0B2F77E9;
// Where a normal railing run leaves the new planks, in the order the freeze method visits them.
struct PropPose {
    float x, y, z, rx, ry, rz;
};
constexpr PropPose kPlankPoses[] = {
    {-2351.0347f, -5521.8027f, 6.5181f, -1.5708f, 3.1412f, 0.0f},
    {-2351.2085f, -5521.8242f, 6.5207f, -1.5708f, 0.0f, 0.0f},
    {-2351.3833f, -5521.8242f, 6.5207f, -1.5708f, 0.0f, 0.0f},
    {-2351.5579f, -5521.8242f, 6.5207f, -1.5708f, 0.0f, 0.0f},
    {-2351.7327f, -5521.8257f, 6.5207f, -1.5708f, 0.0001f, 0.0f},
};

// Steps chore class, and its method (self) that fills self+0x848 with the scene's three planks.
constexpr std::uint32_t kStepsClass = 0x489B;
constexpr std::uint32_t kStepsGetPlanks = 0x3ACDCF;
constexpr std::size_t kStepsPlanks = 0x848;
constexpr int kStepsPlankCount = 3;

// INTERIOR::DISABLE_INTERIOR, CAMERA::_INITIATE_SCREEN_FADE_OUT and CAMERA::_REVOKE_SCREEN_FADE_OUT. The host binds
// unnamed natives under the engine hash of "_0x" and their native id.
constexpr std::uint64_t kDisableInterior = shvi::sdk::EngineHash("_0x26FA619ECE2C18F9");
constexpr std::uint64_t kScreenFadeOut = shvi::sdk::EngineHash("_0xF9D89F596FC8A650");
constexpr std::uint64_t kRevokeScreenFadeOut = shvi::sdk::EngineHash("_0x4CEEDCC24AA10604");
// The fade id the game's chores use.
constexpr std::uint32_t kFadeId = 0xB87699D7;
constexpr std::int32_t kFadeMs = 500;
constexpr std::int32_t kFadeFlags = 0x15;
// How long the interior stays unloaded, and the longest wait for it to load again.
constexpr std::uint32_t kUnloadMs = 500;
constexpr ULONGLONG kReloadTimeoutMs = 5000;

struct NativeContext {
    std::uint64_t* args;
    std::uint64_t* ret;
    std::uint32_t argCount;
    std::uint32_t retCount;
};
using Handler = void (*)(NativeContext*);
using TlsArrayThunk = std::uintptr_t (*)();
using XInputGetStateFn = DWORD(WINAPI*)(DWORD, XINPUT_STATE*);

std::uintptr_t g_image = 0;
TlsArrayThunk g_tlsThunk = nullptr;
Handler g_originalInput = nullptr;
XInputGetStateFn g_xinputGetState = nullptr;
std::atomic<std::uint64_t> g_interaction{0};
std::atomic<ULONGLONG> g_lastSeen{0};
alignas(16) std::uint8_t g_standIn[kStandInSize];

void Log(const char* fmt, auto... args) {
    char line[256];
    std::snprintf(line, sizeof(line), fmt, args...);
    shvi::api()->log(line);
}

[[noreturn]] void Idle(const char* why) {
    Log("task_skip: %s, idle", why);
    for (;;) shvi::wait(60000);
}

std::uint64_t ReadQ(std::uint64_t at) {
    __try {
        return at ? *reinterpret_cast<const std::uint64_t*>(at) : 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

bool IsGameImage(std::uintptr_t base) {
    __try {
        auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
        auto nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
        return nt->Signature == IMAGE_NT_SIGNATURE && nt->FileHeader.TimeDateStamp == kPeStamp;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

std::uintptr_t FindGameImage() {
    MEMORY_BASIC_INFORMATION mbi{};
    for (std::uintptr_t at = 0x10000; VirtualQuery(reinterpret_cast<void*>(at), &mbi, sizeof mbi) == sizeof mbi;
         at = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize) {
        const auto base = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress);
        const bool readable = mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS));
        if (readable && base == reinterpret_cast<std::uintptr_t>(mbi.AllocationBase) && IsGameImage(base)) return base;
        if (mbi.RegionSize == 0) break;
    }
    return 0;
}

// The host may rewrite the title's `mov rax, gs:[58h]` into a call to a thunk that returns the TLS array.
void ResolveTlsThunk() {
    auto site = reinterpret_cast<const std::uint8_t*>(g_image + kScopeLeaveRva + kScopeLeaveGsRead);
    if (site[0] != 0xE8) return;
    std::int32_t rel;
    std::memcpy(&rel, site + 1, 4);
    g_tlsThunk = reinterpret_cast<TlsArrayThunk>(reinterpret_cast<std::uintptr_t>(site) + 5 + rel);
}

// Bytecode offset in "shared" of the innermost script frame, and its first argument. False outside "shared".
bool SharedFrame(std::uintptr_t& pc, std::uint64_t& self) {
    __try {
        auto tlsArray = reinterpret_cast<const std::uintptr_t*>(g_tlsThunk ? g_tlsThunk() : __readgsqword(0x58));
        if (!tlsArray || !tlsArray[0]) return false;
        const std::uintptr_t thread = *reinterpret_cast<const std::uintptr_t*>(tlsArray[0] + kTlsScriptThread);
        if (!thread) return false;
        const std::uintptr_t frame = *reinterpret_cast<const std::uintptr_t*>(thread + kThreadFrame);
        const std::uintptr_t program = *reinterpret_cast<const std::uintptr_t*>(frame + kFrameProgram);
        if (!program || *reinterpret_cast<const std::uint32_t*>(program + kProgramNameHash) != kSharedLibrary) return false;
        const std::uintptr_t code = *reinterpret_cast<const std::uintptr_t*>(program + kProgramCode);
        pc = *reinterpret_cast<const std::uintptr_t*>(frame + kFramePc) - code;
        const auto args = *reinterpret_cast<const std::uint64_t* const*>(frame + kFrameArgs);
        self = args ? args[0] : 0;
        return self != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

std::uint32_t ReadD(std::uint64_t at) {
    __try {
        return at ? *reinterpret_cast<const std::uint32_t*>(at) : 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

// Type id of a script object, from its type descriptor.
std::uint32_t ClassOf(std::uint64_t object) {
    return ReadD(ReadQ(object) + kTypeId);
}

bool IsPlainChore(std::uint64_t object) {
    const std::uint32_t id = ClassOf(object);
    for (const std::uint32_t chore : kPlainChoreClasses)
        if (id == chore) return true;
    return false;
}

bool IsPaint(std::uint64_t object) {
    return ClassOf(object) == kPaintClass;
}

// True once the player has picked a paint colour.
bool PaintColourPicked(std::uint64_t paint) {
    return ReadQ(paint + kPaintWallEntities) != 0;
}

bool AsksForRt(const NativeContext* ctx) {
    __try {
        return ctx->argCount >= 1 && static_cast<std::uint32_t>(ctx->args[0]) == kInputContextRt;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// The drywall hold prompt asking for RT, or any input check by the paint chore.
void InputDetour(NativeContext* ctx) {
    std::uintptr_t pc = 0;
    std::uint64_t self = 0;
    if (SharedFrame(pc, self)) {
        const bool holdPrompt = pc >= kHoldPromptStart && pc < kHoldPromptEnd && AsksForRt(ctx);
        if (holdPrompt || IsPaint(self) || IsPlainChore(self)) {
            g_interaction = self;
            g_lastSeen = GetTickCount64();
        }
    }
    g_originalInput(ctx);
}

// Props passed to FREEZE_ENTITY_POSITION while the railing fix runs the freeze method.
constexpr int kMaxCaptured = 8;
Handler g_originalFreeze = nullptr;
bool g_captureFreeze = false;
shvi_entity_ref g_captured[kMaxCaptured];
int g_capturedCount = 0;

void FreezeDetour(NativeContext* ctx) {
    g_originalFreeze(ctx);
    if (g_captureFreeze && g_capturedCount < kMaxCaptured && ctx->argCount >= 2)
        g_captured[g_capturedCount++] = {ctx->args[0], ctx->args[1]};
}

bool Hook(std::uintptr_t rva, void* detour, void* original) {
    void* target = reinterpret_cast<void*>(g_image + rva);
    return MH_CreateHook(target, detour, reinterpret_cast<void**>(original)) == MH_OK && MH_EnableHook(target) == MH_OK;
}

bool InstallHooks() {
    return MH_Initialize() == MH_OK && Hook(kGetInputActionRva, reinterpret_cast<void*>(&InputDetour), &g_originalInput) &&
           Hook(kFreezeEntityPositionRva, reinterpret_cast<void*>(&FreezeDetour), &g_originalFreeze);
}

// True while the player is in a scripted interaction.
bool InTask() {
    __try {
        auto threads = *reinterpret_cast<std::uintptr_t* const*>(g_image + kThreadArrayRva);
        const std::uint16_t count = *reinterpret_cast<const std::uint16_t*>(g_image + kThreadCountRva);
        if (!threads || count > 4096) return false;
        for (std::uint16_t i = 0; i < count; ++i) {
            const std::uintptr_t t = threads[i];
            if (!t) continue;
            const std::uintptr_t program = *reinterpret_cast<const std::uintptr_t*>(t + kPoolThreadProgram);
            if (!program || *reinterpret_cast<const std::uint32_t*>(program + kProgramNameHash) != kFlagProgram) continue;
            const std::uintptr_t statics = *reinterpret_cast<const std::uintptr_t*>(t + kPoolThreadStatics);
            return statics && *reinterpret_cast<const std::uint32_t*>(statics + kTaskFlag) == 1;
        }
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Buttons of the first connected XInput controller, or 0.
WORD PadButtons() {
    if (!g_xinputGetState) return 0;
    for (DWORD i = 0; i < XUSER_MAX_COUNT; ++i) {
        XINPUT_STATE st{};
        if (g_xinputGetState(i, &st) == ERROR_SUCCESS) return st.Gamepad.wButtons;
    }
    return 0;
}

// Runs a method of "shared" that takes only the object.
void CallMethod(std::uint32_t offset, std::uint64_t object) {
    shvi::script_function_call(kSharedLibrary, offset, &object, 1, nullptr, 0);
}

// Railing: let the game freeze its props, hide the nail gun and move each plank to where a normal run leaves it.
void PlaceRailingProps(std::uint64_t interaction) {
    using namespace shvi::nativedb;
    g_capturedCount = 0;
    g_captureFreeze = true;
    CallMethod(kRailingFreeze, interaction);
    g_captureFreeze = false;
    int placed = 0;
    for (int i = 0; i < g_capturedCount; ++i) {
        const shvi_entity_ref e = g_captured[i];
        if (ENTITY::GET_ENTITY_MODEL(e) == kNailGunModel) {
            ENTITY::SET_ENTITY_VISIBLE(e, false);
            ENTITY::SET_ENTITY_COLLISION(e, false, false, false);
            continue;
        }
        if (placed >= static_cast<int>(std::size(kPlankPoses))) break;
        const PropPose& p = kPlankPoses[placed];
        ENTITY::SET_ENTITY_COORDS_NO_OFFSET(e, Vec3{p.x, p.y, p.z, 0}, false, false, false, 0.0f);
        ENTITY::SET_ENTITY_ROTATION(e, Vec3{p.rx, p.ry, p.rz, 0}, 2, true);
        ENTITY::FREEZE_ENTITY_POSITION(e, true);
        ++placed;
    }
}

// The steps scene's planks, from the chore's own lookup. Returns how many.
int StepsPlanks(std::uint64_t steps, shvi_entity_ref (&out)[kStepsPlankCount]) {
    CallMethod(kStepsGetPlanks, steps);
    const std::uint64_t planks = ReadQ(steps + kStepsPlanks);
    const int n = planks ? std::min(static_cast<int>(ReadD(planks + kArrayCount)), kStepsPlankCount) : 0;
    for (int i = 0; i < n; ++i) {
        const std::uint64_t at = planks + kArrayData + i * sizeof(shvi_entity_ref);
        out[i] = {ReadQ(at), ReadQ(at + 8)};
    }
    return n;
}

// Sets b_skip on the interaction's scene, then aborts the scene. The abort callback runs on a stand-in object
// that holds only the type header and the scene, so its camera branch never runs.
int SkipTask(std::uint64_t interaction) {
    using namespace shvi::nativedb;
    const std::uint64_t header = ReadQ(interaction);
    const std::uint64_t scene = ReadQ(interaction + kObjScene);
    if (!header || !scene) return -100;

    const std::uint32_t chore = ClassOf(interaction);
    if (chore == kRailingClass) PlaceRailingProps(interaction);

    // Paint: run the game's own steps that show the painted wall, save the colour and remove the roller marks.
    if (chore == kPaintClass) {
        CallMethod(kPaintShowWall, interaction);
        CallMethod(kPaintRemoveDecals, interaction);
    }

    // Steps: the abort leaves the carried plank in the player's hand.
    shvi_entity_ref planks[kStepsPlankCount]{};
    const int plankCount = chore == kStepsClass ? StepsPlanks(interaction, planks) : 0;

    std::uint64_t boolArgs[2] = {interaction, kBoolSkip << 32 | kSceneBoolKind};
    shvi::script_function_call(kSharedLibrary, kSceneBoolHandler, boolArgs, 2, nullptr, 0);

    std::memset(g_standIn, 0, sizeof g_standIn);
    std::memcpy(g_standIn, &header, sizeof header);
    std::memcpy(g_standIn + kObjScene, &scene, sizeof scene);
    const std::uint32_t noCamera = 0xFFFFFFFF;
    std::memcpy(g_standIn + kObjCamera, &noCamera, sizeof noCamera);
    std::uint64_t abortArgs[2] = {reinterpret_cast<std::uint64_t>(g_standIn), 0};
    const int rc = shvi::script_function_call(kSharedLibrary, kSceneAbortCallback, abortArgs, 2, nullptr, 0);

    for (int i = 0; i < plankCount; ++i)
        if (ENTITY::IS_ENTITY_ATTACHED(planks[i])) ENTITY::DETACH_ENTITY(planks[i], false, true);
    return rc;
}

// Reloads the interior the player stands in, behind a short fade, so it shows the finished chore.
void RefreshInterior() {
    using namespace shvi::nativedb;
    for (const std::uint64_t id : {kDisableInterior, kScreenFadeOut, kRevokeScreenFadeOut}) {
        if (!shvi::api()->native_exists(id)) {
            Log("task_skip: refresh skipped, native %016llX not bound", id);
            return;
        }
    }
    const std::int32_t interior = INTERIOR::GET_INTERIOR_FROM_ENTITY(PLAYER::PLAYER_PED_ID());
    if (!interior) {
        Log("task_skip: refresh skipped, player not in an interior");
        return;
    }
    shvi::invoke(kScreenFadeOut, kFadeId, kFadeMs, 0, 0, 0, 0, 0, kFadeFlags);
    shvi::wait(kFadeMs);
    shvi::invoke(kDisableInterior, interior, 1);
    shvi::wait(kUnloadMs);
    shvi::invoke(kDisableInterior, interior, 0);
    const ULONGLONG start = GetTickCount64();
    while (!INTERIOR::IS_INTERIOR_READY(interior) && GetTickCount64() - start < kReloadTimeoutMs) shvi::wait(50);
    Log("task_skip: interior %d reloaded, ready %d after %llu ms", interior, INTERIOR::IS_INTERIOR_READY(interior) ? 1 : 0,
        GetTickCount64() - start);
    shvi::invoke(kRevokeScreenFadeOut, kFadeId, kFadeMs, kFadeFlags);
}

enum class Mode { Idle, Prompt, Decided };

void ScriptMain(void*) {
    g_image = FindGameImage();
    if (!g_image) Idle("game image not found");
    if (!SHVI_API_HAS(shvi::api(), hud_help_clear)) Idle("needs ScriptHook VI ABI 1.8");
    ResolveTlsThunk();
    if (!InstallHooks()) Idle("hook failed");
    if (HMODULE x = LoadLibraryW(L"xinput1_4.dll"))
        g_xinputGetState = reinterpret_cast<XInputGetStateFn>(GetProcAddress(x, "XInputGetState"));
    if (!g_xinputGetState) Idle("XInput not found");
    shvi::api()->log("task_skip: ready");

    Mode mode = Mode::Idle;
    std::uint64_t helpId = 0;
    ULONGLONG taskStart = 0;
    WORD lastButtons = 0;
    bool refreshPending = false;
    auto closePrompt = [&] {
        if (helpId) shvi::hud_help_clear(helpId);
        helpId = 0;
    };
    for (;;) {
        const ULONGLONG now = GetTickCount64();
        const bool inTask = InTask();
        if (!inTask) taskStart = now;
        const WORD buttons = PadButtons();
        const WORD pressed = buttons & ~lastButtons;
        lastButtons = buttons;

        if (refreshPending && !inTask) {
            refreshPending = false;
            RefreshInterior();
        }
        if (!inTask && mode != Mode::Idle) {
            closePrompt();
            g_lastSeen = 0;
            mode = Mode::Idle;
        }
        switch (mode) {
        case Mode::Idle:
            // Offer only for a task whose chore asked for input during this interaction. Paint waits for a colour.
            if (inTask && g_lastSeen.load() != 0 && g_lastSeen.load() >= taskStart &&
                (!IsPaint(g_interaction.load()) || PaintColourPicked(g_interaction.load()))) {
                shvi::hud_help_show(kPromptText, kKeepShowing, &helpId);
                mode = Mode::Prompt;
            }
            break;
        case Mode::Prompt:
            if (pressed & XINPUT_GAMEPAD_DPAD_DOWN) {
                closePrompt();
                const int rc = SkipTask(g_interaction.load());
                Log("task_skip: skip returned %d", rc);
                if (rc == 0) {
                    shvi::hud_subtitle_show(kSkippedText, kSubtitleMs);
                    refreshPending = true;
                }
                mode = Mode::Decided;
            } else if (pressed & XINPUT_GAMEPAD_DPAD_UP) {
                closePrompt();
                mode = Mode::Decided;
            }
            break;
        case Mode::Decided:
            break;
        }
        shvi::wait(0);
    }
}

}  // namespace

extern "C" SHVI_PLUGIN_EXPORT int shvi_plugin_load(const shvi_api* a) {
    if (!shvi_api_compatible(a)) return SHVI_E_ABI_MISMATCH;
    shvi::api() = a;
    return a->script_register(SHVI_THIS_MODULE, ScriptMain, nullptr);
}
