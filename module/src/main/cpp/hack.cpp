#include <cstdint>
#include <cstring>
#include <cstdio>
#include <unistd.h>
#include <dlfcn.h>
#include <link.h>
#include <string>
#include <EGL/egl.h>
#include <GLES3/gl3.h>

#include "hack.h"
#include "log.h"
#include "game.h"
#include "utils.h"
#include "xdl.h"
#include "imgui.h"
#include "imgui_internal.h"
#include "imgui_impl_android.h"
#include "imgui_impl_opengl3.h"
#include "MemoryPatch.h"

static int                  g_GlHeight = 0, g_GlWidth = 0;
static bool                 g_IsSetup = false;
static bool                 g_PatchesReady = false;
static std::string          g_IniFileName = "";
static bool                 g_MenuOpen = true;
static char                 g_StatusMsg[96] = "[SAFE - TAP SWITCH]";

// Toggles State
static bool bGodMode     = false;
static bool bNoWobble    = false;
static bool bFreeBuy     = false;
static bool bNoSpend     = false;
static bool bUnlockAll   = false;
static bool bRemoveAds   = false;

constexpr const char* HEX_RET_VOID = "C0 03 5F D6";
constexpr const char* HEX_RET_ZERO = "00 00 80 52 C0 03 5F D6";
constexpr const char* HEX_RET_ONE  = "20 00 80 52 C0 03 5F D6";

constexpr uintptr_t RVA_TAKE_CURRENCY_1 = 0x2B169AC;
constexpr uint32_t  EXPECTED_SIG_TAKE_1 = 0xF81A0FFE;

struct ModPatches {
    MemoryPatch godModeGameOver;
    MemoryPatch canAcceptMove;
    MemoryPatch noWobble1;
    MemoryPatch noWobble2;
    MemoryPatch takeCurrency1;
    MemoryPatch takeCurrency2;
    MemoryPatch takeCurrencyNoAnalytics;
    MemoryPatch hasEnoughCurrency;
    MemoryPatch hasEnoughDynamite;
    MemoryPatch isUnlocked;
    MemoryPatch isCharUnlocked;
    MemoryPatch charMgrIsCharUnlocked;
    MemoryPatch hideCharBadge;
    MemoryPatch shouldHideChar;
    MemoryPatch customIsLocked1;
    MemoryPatch customIsLocked2;
    MemoryPatch removeAdsBackend;
} patches;

struct Il2CppMapInfo {
    uintptr_t load_bias = 0;
    uintptr_t seg_start = 0;
    uintptr_t seg_end   = 0;
    bool      found     = false;
};

static int DlIterCallback(struct dl_phdr_info* info, size_t size, void* data) {
    (void)size;
    if (!info || !info->dlpi_name || !info->dlpi_name[0]) return 0;
    if (!strstr(info->dlpi_name, "libil2cpp.so")) return 0;

    auto* out = static_cast<Il2CppMapInfo*>(data);
    out->load_bias = static_cast<uintptr_t>(info->dlpi_addr);

    for (int i = 0; i < info->dlpi_phnum; ++i) {
        const auto& ph = info->dlpi_phdr[i];
        if (ph.p_type != PT_LOAD) continue;
        uintptr_t start = out->load_bias + static_cast<uintptr_t>(ph.p_vaddr);
        uintptr_t end   = start + static_cast<uintptr_t>(ph.p_memsz);
        uintptr_t target = out->load_bias + RVA_TAKE_CURRENCY_1;
        if (target >= start && (target + sizeof(uint32_t)) <= end) {
            out->seg_start = start;
            out->seg_end   = end;
            out->found     = true;
            return 1;
        }
    }
    return 0;
}

static bool IsRangeReadableInMaps(uintptr_t addr, size_t len) {
    FILE* fp = fopen("/proc/self/maps", "r");
    if (!fp) return false;

    char line[512];
    bool ok = false;
    while (fgets(line, sizeof(line), fp)) {
        unsigned long start = 0, end = 0;
        char perms[8] = {0};
        if (sscanf(line, "%lx-%lx %4s", &start, &end, perms) == 3) {
            uintptr_t s = static_cast<uintptr_t>(start);
            uintptr_t e = static_cast<uintptr_t>(end);
            if (addr >= s && (addr + len) <= e && perms[0] == 'r') {
                ok = true;
                break;
            }
        }
    }
    fclose(fp);
    return ok;
}

static uintptr_t FindVerifiedBase(uint32_t* out_sig) {
    Il2CppMapInfo info{};
    dl_iterate_phdr(DlIterCallback, &info);

    if (!info.found || info.load_bias == 0) {
        LOGE("FindVerifiedBase: libil2cpp segment not found for RVA 0x%lX", (unsigned long)RVA_TAKE_CURRENCY_1);
        return 0;
    }

    uintptr_t target_addr = info.load_bias + RVA_TAKE_CURRENCY_1;
    if (!IsRangeReadableInMaps(target_addr, sizeof(uint32_t))) {
        LOGE("FindVerifiedBase: target 0x%lX not readable in /proc/self/maps", (unsigned long)target_addr);
        return 0;
    }

    uint32_t sig = 0;
    memcpy(&sig, reinterpret_cast<const void*>(target_addr), sizeof(uint32_t));
    if (out_sig) *out_sig = sig;

    LOGI("FindVerifiedBase: bias=0x%lX target=0x%lX sig=0x%X",
         (unsigned long)info.load_bias, (unsigned long)target_addr, sig);
    return info.load_bias;
}

static bool InitPatchesSafe() {
    if (g_PatchesReady) return true;

    uint32_t sig = 0;
    uintptr_t base = FindVerifiedBase(&sig);

    if (base == 0) {
        snprintf(g_StatusMsg, sizeof(g_StatusMsg), "[ERR: BASE NOT IN RANGE]");
        return false;
    }

    if (sig != EXPECTED_SIG_TAKE_1) {
        snprintf(g_StatusMsg, sizeof(g_StatusMsg), "[SIG MISMATCH: 0x%X]", sig);
        return false;
    }

    // God Mode & Movement (keeps coin pickup intact)
    patches.godModeGameOver         = MemoryPatch::createWithHex(base + 0x2CD00D0, HEX_RET_VOID);
    patches.canAcceptMove           = MemoryPatch::createWithHex(base + 0x2CB1F58, HEX_RET_ONE);
    patches.noWobble1               = MemoryPatch::createWithHex(base + 0x2C722C4, HEX_RET_VOID);
    patches.noWobble2               = MemoryPatch::createWithHex(base + 0x2C82D28, HEX_RET_VOID);

    // Economy & No Spend
    patches.takeCurrency1           = MemoryPatch::createWithHex(base + 0x2B169AC, HEX_RET_ZERO);
    patches.takeCurrency2           = MemoryPatch::createWithHex(base + 0x2B1F7BC, HEX_RET_ZERO);
    patches.takeCurrencyNoAnalytics = MemoryPatch::createWithHex(base + 0x2B1F844, HEX_RET_VOID);
    patches.hasEnoughCurrency       = MemoryPatch::createWithHex(base + 0x2AFBE00, HEX_RET_ONE);
    patches.hasEnoughDynamite       = MemoryPatch::createWithHex(base + 0x2AFBDC8, HEX_RET_ONE);

    // Unlocks (CharacterManager + CustomizationsManager + HiddenCharacterManager)
    patches.isUnlocked              = MemoryPatch::createWithHex(base + 0x2AB1110, HEX_RET_ONE);
    patches.isCharUnlocked          = MemoryPatch::createWithHex(base + 0x2AB1390, HEX_RET_ONE);
    patches.charMgrIsCharUnlocked   = MemoryPatch::createWithHex(base + 0x2B23D98, HEX_RET_ONE);
    patches.hideCharBadge           = MemoryPatch::createWithHex(base + 0x2AB131C, HEX_RET_ZERO);
    patches.shouldHideChar          = MemoryPatch::createWithHex(base + 0x2B295F4, HEX_RET_ZERO);
    patches.customIsLocked1         = MemoryPatch::createWithHex(base + 0x2A87474, HEX_RET_ZERO);
    patches.customIsLocked2         = MemoryPatch::createWithHex(base + 0x2BF02DC, HEX_RET_ZERO);

    // RemoveAdsManager direct backend flag
    patches.removeAdsBackend        = MemoryPatch::createWithHex(base + 0x2AF4BD4, HEX_RET_ONE);

    LOGI("InitPatchesSafe: valid -> charMgr=%d locked1=%d locked2=%d ads=%d",
         patches.charMgrIsCharUnlocked.isValid(),
         patches.customIsLocked1.isValid(),
         patches.customIsLocked2.isValid(),
         patches.removeAdsBackend.isValid());

    snprintf(g_StatusMsg, sizeof(g_StatusMsg), "[ACTIVE - VERIFIED]");
    g_PatchesReady = true;
    return true;
}

static void SafeModify(MemoryPatch& p) {
    if (p.isValid()) p.Modify();
}

static void SafeRestore(MemoryPatch& p) {
    if (p.isValid()) p.Restore();
}

static void SyncEconomyPatches() {
    if (!g_PatchesReady) return;

    if (bFreeBuy) {
        SafeModify(patches.hasEnoughCurrency);
        SafeModify(patches.hasEnoughDynamite);
    } else {
        SafeRestore(patches.hasEnoughCurrency);
        SafeRestore(patches.hasEnoughDynamite);
    }

    if (bNoSpend) {
        SafeModify(patches.takeCurrency1);
        SafeModify(patches.takeCurrency2);
        SafeModify(patches.takeCurrencyNoAnalytics);
    } else {
        SafeRestore(patches.takeCurrency1);
        SafeRestore(patches.takeCurrency2);
        SafeRestore(patches.takeCurrencyNoAnalytics);
    }
}

bool RoyalSwitch(const char* label, bool* v) {
    ImGuiWindow* window = ImGui::GetCurrentWindow();
    if (window->SkipItems) return false;

    ImGuiContext& g = *GImGui;
    const ImGuiStyle& style = g.Style;
    const ImGuiID id = window->GetID(label);

    float height = 42.0f;
    float width = 76.0f;
    float avail_w = ImGui::GetContentRegionAvail().x;

    ImVec2 pos = window->DC.CursorPos;
    ImRect total_bb(pos, ImVec2(pos.x + avail_w, pos.y + height + 8.0f));
    ImGui::ItemSize(total_bb, style.FramePadding.y);
    if (!ImGui::ItemAdd(total_bb, id)) return false;

    bool hovered, held;
    bool pressed = ImGui::ButtonBehavior(total_bb, id, &hovered, &held);
    if (pressed) {
        if (InitPatchesSafe()) {
            *v = !(*v);
        }
    }

    ImDrawList* draw_list = window->DrawList;

    ImU32 gold_col = IM_COL32(235, 195, 100, 255);
    ImU32 text_col = *v ? IM_COL32(255, 255, 255, 255) : IM_COL32(205, 205, 212, 235);
    draw_list->AddCircleFilled(ImVec2(pos.x + 10.0f, pos.y + height * 0.5f), 4.5f, gold_col);

    ImVec2 sw_min(pos.x + avail_w - width - 8.0f, pos.y + 4.0f);
    ImVec2 sw_max(sw_min.x + width, sw_min.y + height - 8.0f);
    float radius = (sw_max.y - sw_min.y) * 0.5f;

    std::string full_label = std::string(label) + (*v ? " [ON]" : " [OFF]");
    float max_text_w = (sw_min.x - pos.x) - 30.0f;
    if (max_text_w < 40.0f) max_text_w = 40.0f;

    ImVec2 text_pos(pos.x + 24.0f, pos.y + (height - ImGui::GetTextLineHeight()) * 0.5f);
    draw_list->PushClipRect(ImVec2(text_pos.x, pos.y), ImVec2(text_pos.x + max_text_w, pos.y + height), true);
    draw_list->AddText(text_pos, text_col, full_label.c_str());
    draw_list->PopClipRect();

    ImU32 bg_col = *v ? IM_COL32(200, 25, 25, 255) : IM_COL32(45, 45, 52, 255);
    ImU32 border_col = *v ? IM_COL32(255, 190, 70, 255) : IM_COL32(100, 100, 110, 180);

    if (*v) {
        draw_list->AddRectFilled(ImVec2(sw_min.x - 3, sw_min.y - 3), ImVec2(sw_max.x + 3, sw_max.y + 3), IM_COL32(220, 30, 30, 70), radius + 3);
    }
    draw_list->AddRectFilled(sw_min, sw_max, bg_col, radius);
    draw_list->AddRect(sw_min, sw_max, border_col, radius, 0, 2.0f);

    float knob_x = *v ? (sw_max.x - radius) : (sw_min.x + radius);
    ImU32 knob_col = *v ? IM_COL32(255, 235, 175, 255) : IM_COL32(150, 150, 160, 255);
    draw_list->AddCircleFilled(ImVec2(knob_x, sw_min.y + radius), radius - 4.0f, knob_col);

    return pressed && g_PatchesReady;
}

void DrawSectionHeader(const char* title) {
    ImGui::Spacing();
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.92f, 0.76f, 0.38f, 1.0f));
    ImGui::Text("%s", title);
    ImGui::PopStyleColor();
    ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::GetWindowDrawList()->AddLine(p, ImVec2(p.x + ImGui::GetContentRegionAvail().x, p.y), IM_COL32(215, 175, 85, 90), 1.5f);
    ImGui::Spacing();
}

HOOKAF(void, Input, void* thiz, void* ex_ab, void* ex_ac) {
    origInput(thiz, ex_ab, ex_ac);
    ImGui_ImplAndroid_HandleInputEvent((AInputEvent*)thiz);
    return;
}

void SetupImGui() {
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();

    io.IniFilename = g_IniFileName.c_str();
    io.DisplaySize = ImVec2((float)g_GlWidth, (float)g_GlHeight);

    ImGui_ImplAndroid_Init(nullptr);
    ImGui_ImplOpenGL3_Init("#version 300 es");

    ImGuiStyle& style = ImGui::GetStyle();
    style.WindowRounding = 16.0f;
    style.WindowBorderSize = 0.0f;
    style.WindowPadding = ImVec2(20.0f, 18.0f);
    style.Colors[ImGuiCol_WindowBg] = ImVec4(0.06f, 0.06f, 0.08f, 0.94f);

    ImFontConfig font_cfg;
    font_cfg.SizePixels = 22.0f;
    io.Fonts->AddFontDefault(&font_cfg);
    style.ScaleAllSizes(1.15f);
}

void DrawRoyalModMenu() {
    ImGui::SetNextWindowPos(ImVec2(30, 30), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImVec2(210, 68), ImGuiCond_Always);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.08f, 0.05f, 0.05f, 0.92f));
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.75f, 0.10f, 0.10f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.90f, 0.15f, 0.15f, 1.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8, 8));
    ImGui::Begin("##ToggleBtn", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoScrollbar);
    if (ImGui::Button(g_MenuOpen ? "HIDE VIP" : "BLACK X GIMI", ImVec2(-1, -1))) {
        g_MenuOpen = !g_MenuOpen;
    }
    ImGui::End();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(3);

    if (!g_MenuOpen) return;

    float menu_w = (g_GlWidth > 0) ? (g_GlWidth * 0.90f) : 620.0f;
    if (menu_w > 760.0f) menu_w = 760.0f;
    float menu_h = 720.0f;

    ImGui::SetNextWindowPos(ImVec2((g_GlWidth - menu_w) * 0.5f, g_GlHeight * 0.12f), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImVec2(menu_w, menu_h), ImGuiCond_FirstUseEver);

    ImGui::Begin("##BlackXGimiMenu", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse);

    ImVec2 p_min = ImGui::GetWindowPos();
    ImVec2 p_max = ImVec2(p_min.x + ImGui::GetWindowSize().x, p_min.y + ImGui::GetWindowSize().y);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRect(ImVec2(p_min.x + 2, p_min.y + 2), ImVec2(p_max.x - 2, p_max.y - 2), IM_COL32(210, 30, 30, 160), 16.0f, 0, 4.0f);
    dl->AddRect(ImVec2(p_min.x + 8, p_min.y + 8), ImVec2(p_max.x - 8, p_max.y - 8), IM_COL32(225, 180, 80, 220), 12.0f, 0, 2.0f);
    float mid_y = (p_min.y + p_max.y) * 0.5f;
    dl->AddQuadFilled(ImVec2(p_min.x + 8, mid_y - 12), ImVec2(p_min.x + 20, mid_y), ImVec2(p_min.x + 8, mid_y + 12), ImVec2(p_min.x - 4, mid_y), IM_COL32(220, 40, 40, 255));
    dl->AddQuadFilled(ImVec2(p_max.x - 8, mid_y - 12), ImVec2(p_max.x + 4, mid_y), ImVec2(p_max.x - 8, mid_y + 12), ImVec2(p_max.x - 20, mid_y), IM_COL32(220, 40, 40, 255));

    ImGui::SetWindowFontScale(1.30f);
    ImVec2 title_pos = ImGui::GetCursorScreenPos();
    dl->AddText(ImVec2(title_pos.x + 2, title_pos.y + 2), IM_COL32(235, 185, 75, 255), "BLACK X GIMI");
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.92f, 0.14f, 0.14f, 1.0f));
    ImGui::Text("BLACK X GIMI");
    ImGui::PopStyleColor();
    ImGui::SetWindowFontScale(1.0f);
    ImGui::SameLine();
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.92f, 0.78f, 0.45f, 1.0f));
    ImGui::Text("  |  ROYAL VIP");
    ImGui::PopStyleColor();
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.75f, 0.75f, 0.78f, 0.9f));
    ImGui::Text("BLACK & CRIMSON GOLD EDITION");
    ImGui::PopStyleColor();
    ImGui::Spacing();

    DrawSectionHeader("GOD MODE & MOVEMENT");
    if (RoyalSwitch("God Mode (No Crash)", &bGodMode)) {
        if (bGodMode) {
            SafeModify(patches.godModeGameOver);
            SafeModify(patches.canAcceptMove);
        } else {
            SafeRestore(patches.godModeGameOver);
            SafeRestore(patches.canAcceptMove);
        }
    }
    if (RoyalSwitch("No Wobble (No Stumble)", &bNoWobble)) {
        if (bNoWobble) {
            SafeModify(patches.noWobble1);
            SafeModify(patches.noWobble2);
        } else {
            SafeRestore(patches.noWobble1);
            SafeRestore(patches.noWobble2);
        }
    }

    DrawSectionHeader("CURRENCY & FREE SHOP");
    if (RoyalSwitch("Free Buy (Tap To Buy)", &bFreeBuy)) {
        SyncEconomyPatches();
    }
    if (RoyalSwitch("No Spend (Keep Currency)", &bNoSpend)) {
        SyncEconomyPatches();
    }
    if (RoyalSwitch("Remove Ads (Backend)", &bRemoveAds)) {
        if (bRemoveAds) {
            SafeModify(patches.removeAdsBackend);
        } else {
            SafeRestore(patches.removeAdsBackend);
        }
    }

    DrawSectionHeader("UNLOCKS & UTILITY");
    if (RoyalSwitch("Unlock All Characters", &bUnlockAll)) {
        if (bUnlockAll) {
            SafeModify(patches.isUnlocked);
            SafeModify(patches.isCharUnlocked);
            SafeModify(patches.charMgrIsCharUnlocked);
            SafeModify(patches.hideCharBadge);
            SafeModify(patches.shouldHideChar);
            SafeModify(patches.customIsLocked1);
            SafeModify(patches.customIsLocked2);
        } else {
            SafeRestore(patches.isUnlocked);
            SafeRestore(patches.isCharUnlocked);
            SafeRestore(patches.charMgrIsCharUnlocked);
            SafeRestore(patches.hideCharBadge);
            SafeRestore(patches.shouldHideChar);
            SafeRestore(patches.customIsLocked1);
            SafeRestore(patches.customIsLocked2);
        }
    }

    ImGui::Spacing();
    ImVec2 dot_pos = ImGui::GetCursorScreenPos();
    dl->AddCircleFilled(ImVec2(dot_pos.x + 6.0f, dot_pos.y + ImGui::GetTextLineHeight() * 0.5f), 4.5f, IM_COL32(235, 195, 100, 255));
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + 18.0f);
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.92f, 0.76f, 0.38f, 1.0f));
    ImGui::Text("Status: ");
    ImGui::PopStyleColor();
    ImGui::SameLine();
    ImGui::PushStyleColor(ImGuiCol_Text, g_PatchesReady ? ImVec4(0.20f, 0.90f, 0.40f, 1.0f) : ImVec4(0.95f, 0.65f, 0.20f, 1.0f));
    ImGui::Text("%s", g_StatusMsg);
    ImGui::PopStyleColor();

    ImGui::SetCursorPosY(ImGui::GetWindowSize().y - 46.0f);
    ImGui::GetWindowDrawList()->AddLine(
        ImGui::GetCursorScreenPos(),
        ImVec2(ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x, ImGui::GetCursorScreenPos().y),
        IM_COL32(215, 175, 85, 90),
        1.0f
    );
    ImGui::Spacing();
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.85f, 0.70f, 0.40f, 0.95f));
    ImGui::Text("TAP [HIDE VIP] TO MINIMIZE | ROYAL EDITION");
    ImGui::PopStyleColor();
    ImGui::End();
}

using eglSwapBuffers_t = EGLBoolean (*)(EGLDisplay, EGLSurface);
static eglSwapBuffers_t old_eglSwapBuffers = nullptr;

static EGLBoolean hook_eglSwapBuffers(EGLDisplay dpy, EGLSurface surface) {
    if (!old_eglSwapBuffers) return EGL_FALSE;
    eglQuerySurface(dpy, surface, EGL_WIDTH, &g_GlWidth);
    eglQuerySurface(dpy, surface, EGL_HEIGHT, &g_GlHeight);
    if (!g_IsSetup) {
        SetupImGui();
        g_IsSetup = true;
    }
    ImGuiIO& io = ImGui::GetIO();
    ImGui_ImplOpenGL3_NewFrame();
    ImGui_ImplAndroid_NewFrame(g_GlWidth, g_GlHeight);
    ImGui::NewFrame();
    DrawRoyalModMenu();
    ImGui::Render();
    glViewport(0, 0, (int)io.DisplaySize.x, (int)io.DisplaySize.y);
    ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
    return old_eglSwapBuffers(dpy, surface);
}

void hack_prepare(const char* _game_data_dir) {
    LOGI("hack thread: %d", gettid());
    g_IniFileName = std::string(_game_data_dir) + "/files/imgui.ini";
    sleep(3);

    void* sym_input = DobbySymbolResolver("/system/lib/libinput.so", "_ZN7android13InputConsumer21initializeMotionEventEPNS_11MotionEventEPKNS_12InputMessageE");
    if (NULL != sym_input) {
        DobbyHook((void*)sym_input, (dobby_dummy_func_t)myInput, (dobby_dummy_func_t*)&origInput);
    }

    void* egl_handle = xdl_open("libEGL.so", 0);
    if (egl_handle != nullptr) {
        void* eglSwapBuffers = xdl_sym(egl_handle, "eglSwapBuffers", nullptr);
        if (eglSwapBuffers != nullptr) {
            utils::hook(eglSwapBuffers, (func_t)hook_eglSwapBuffers, (func_t*)&old_eglSwapBuffers);
        }
        xdl_close(egl_handle);
    }
}
