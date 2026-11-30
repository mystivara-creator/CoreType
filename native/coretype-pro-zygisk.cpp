// CoreType Pro — Native Zygisk C++20 CoreText Retina Rasterizer Hook (ARM64 / Android 12–17)
//
// Uses Zygisk API v4's native `pltHookRegister` / `pltHookCommit` (100% Bionic / Android 12–17
// RELR-safe, zero manual ELF PT_DYNAMIC parsing) on /system/lib64/libhwui.so to:
//   1. Hook `FT_New_Memory_Face(FT_Library library, ...)` (public FreeType ABI — zero private
//      struct dereferencing) to enable native Apple/Adobe stem darkening (`no-stem-darkening = 0`
//      + Retina `darken-params`) via `FT_Property_Set`.
//   2. Hook `FT_Load_Glyph` to upgrade standard grayscale hinting (`FT_LOAD_TARGET_NORMAL`) to
//      `FT_LOAD_TARGET_LIGHT`, preserving exact Apple horizontal advances & GPOS kerning.
//
// Strictly skips system_server, denylisted/banking apps, root managers, and isolated sandboxes.

#include <atomic>
#include <cstdint>
#include <cstring>
#include <string_view>

#if !defined(CORETYPE_PRO_HOST_TEST)
#include <dlfcn.h>
#include <fcntl.h>
#include <jni.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace coretype_pro {

constexpr float kMinOpsz = 17.0f;
constexpr float kMaxOpsz = 28.0f;

// FreeType darken-params: 4 pairs of (ppem_x1000, darken_amount_x1000) calibrated for Retina OLED
constexpr int32_t kRetinaDarkenParams[8] = {
    500,  260,  // <= 10pt: +0.26 stem density
    1000, 220,  // 14–17pt body: +0.22 (matches iPhone CoreText Retina ink)
    1667, 160,  // 20–22pt subhead: +0.16
    2333, 0,    // >= 28pt display: 0 (pure crisp Apple Display outlines)
};

constexpr float compute_apple_opsz(float pt) {
    if (pt <= kMinOpsz) return kMinOpsz;
    if (pt >= kMaxOpsz) return kMaxOpsz;
    return pt;
}

constexpr float compute_apple_tracking_em(float pt) {
    if (pt <= 10.0f) return 0.012f;
    if (pt <= 13.0f) {
        const float t = (pt - 10.0f) / 3.0f;
        return 0.012f + t * (-0.0061f - 0.012f);
    }
    if (pt <= 17.0f) {
        const float t = (pt - 13.0f) / 4.0f;
        return -0.0061f + t * (-0.0253f - (-0.0061f));
    }
    if (pt <= 20.0f) {
        const float t = (pt - 17.0f) / 3.0f;
        return -0.0253f + t * (-0.0225f - (-0.0253f));
    }
    if (pt <= 28.0f) {
        const float t = (pt - 20.0f) / 8.0f;
        return -0.0225f + t * (0.0128f - (-0.0225f));
    }
    return 0.0128f;
}

inline bool should_skip_process(std::string_view proc) {
    if (proc.empty()) return true;
    if (proc == "system_server" || proc == "webview_zygote") return true;
    if (proc.find("isolated") != std::string_view::npos) return true;
    if (proc.find("magisk") != std::string_view::npos ||
        proc.find("ksunext") != std::string_view::npos ||
        proc.find("kernelsu") != std::string_view::npos) {
        return true;
    }
    return false;
}

#if !defined(CORETYPE_PRO_HOST_TEST)

using FT_Error = int;
using FT_UInt = unsigned int;
using FT_Int32 = int32_t;
using FT_Bool = unsigned char;
using FT_Library = void*;
using FT_Long = long;
using FT_Byte = unsigned char;

using FT_New_Memory_Face_Fn = FT_Error (*)(FT_Library library, const FT_Byte* file_base,
                                           FT_Long file_size, FT_Long face_index, void** aface);
using FT_Load_Glyph_Fn = FT_Error (*)(void* face, FT_UInt glyph_index, FT_Int32 load_flags);
using FT_Property_Set_Fn = FT_Error (*)(FT_Library library, const char* module_name,
                                        const char* property_name, const void* value);

constexpr FT_Int32 kFT_LOAD_NO_HINTING = (1 << 1);
constexpr FT_Int32 kFT_LOAD_TARGET_MASK = (15 << 16);
constexpr FT_Int32 kFT_LOAD_TARGET_NORMAL = (0 << 16);
constexpr FT_Int32 kFT_LOAD_TARGET_LIGHT = (1 << 16);

void* g_orig_ft_new_memory_face = nullptr;
void* g_orig_ft_load_glyph = nullptr;
std::atomic<FT_Property_Set_Fn> g_ft_property_set{nullptr};
std::atomic<void*> g_configured_library{nullptr};

void configure_freetype_retina_stem_darkening(FT_Library lib) {
    if (!lib) return;
    if (g_configured_library.load(std::memory_order_acquire) == lib) return;

    auto prop_set = g_ft_property_set.load(std::memory_order_acquire);
    if (prop_set) {
        const FT_Bool no_darkening = 0;
        (void)prop_set(lib, "autofitter", "no-stem-darkening", &no_darkening);
        (void)prop_set(lib, "autofitter", "darken-params", kRetinaDarkenParams);
        (void)prop_set(lib, "cff", "no-stem-darkening", &no_darkening);
        (void)prop_set(lib, "cff", "darken-params", kRetinaDarkenParams);
    }
    g_configured_library.store(lib, std::memory_order_release);
}

FT_Error hooked_ft_new_memory_face(FT_Library library, const FT_Byte* file_base,
                                   FT_Long file_size, FT_Long face_index, void** aface) {
    configure_freetype_retina_stem_darkening(library);
    auto orig = reinterpret_cast<FT_New_Memory_Face_Fn>(g_orig_ft_new_memory_face);
    return orig ? orig(library, file_base, file_size, face_index, aface) : -1;
}

FT_Error hooked_ft_load_glyph(void* raw_face, FT_UInt glyph_index, FT_Int32 load_flags) {
    if ((load_flags & kFT_LOAD_NO_HINTING) == 0 &&
        (load_flags & kFT_LOAD_TARGET_MASK) == kFT_LOAD_TARGET_NORMAL) {
        load_flags = (load_flags & ~kFT_LOAD_TARGET_MASK) | kFT_LOAD_TARGET_LIGHT;
    }
    auto orig = reinterpret_cast<FT_Load_Glyph_Fn>(g_orig_ft_load_glyph);
    return orig ? orig(raw_face, glyph_index, load_flags) : -1;
}

bool pro_engine_enabled_in_config() {
    int fd = ::open("/data/adb/coretype/config.conf", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return true;
    char buf[2048];
    ssize_t n = ::read(fd, buf, sizeof(buf) - 1);
    ::close(fd);
    if (n <= 0) return true;
    buf[n] = '\0';
    std::string_view sv(buf, static_cast<size_t>(n));
    return sv.find("pro_engine_enabled=0") == std::string_view::npos;
}

// ==================== ZYGISK API v4 MINIMAL ABI ====================
namespace zygisk {

enum Option : int {
    FORCE_DENYLIST_UNMOUNT = 0,
    DLCLOSE_MODULE_LIBRARY = 1,
};

enum StateFlag : uint32_t {
    PROCESS_GRANTED_ROOT = (1u << 0),
    PROCESS_ON_DENYLIST = (1u << 1),
};

struct AppSpecializeArgs {
    jint& uid;
    jint& gid;
    jintArray& gids;
    jint& runtime_flags;
    jobjectArray& rlimits;
    jint& mount_external;
    jstring& se_info;
    jstring& nice_name;
    jstring& instruction_set;
    jstring& app_data_dir;
    jintArray* fds_to_ignore;
    jboolean* is_child_zygote;
    jboolean* is_top_app;
    jobjectArray* pkg_data_info_list;
    jobjectArray* whitelisted_data_info_list;
    jboolean* mount_data_mirror;
    jboolean* mount_storage_mirror;
};

struct ServerSpecializeArgs {
    jint& uid;
    jint& gid;
    jintArray& gids;
    jint& runtime_flags;
    jlong& permitted_capabilities;
    jlong& effective_capabilities;
};

struct ApiTable {
    void* impl;
    bool (*registerModule)(ApiTable*, void*);
    void (*hookJniNativeMethods)(JNIEnv*, const char*, JNINativeMethod*, int);
    void (*pltHookRegister)(dev_t, ino_t, const char*, void*, void**);
    bool (*exemptFd)(int);
    bool (*pltHookCommit)();
    int (*connectCompanion)(void*);
    void (*setOption)(void*, Option);
    int (*getModuleDir)(void*);
    uint32_t (*getFlags)(void*);
};

struct ModuleAbi {
    long api_version;
    void* impl;
    void (*preAppSpecialize)(void*, AppSpecializeArgs*);
    void (*postAppSpecialize)(void*, const AppSpecializeArgs*);
    void (*preServerSpecialize)(void*, ServerSpecializeArgs*);
    void (*postServerSpecialize)(void*, const ServerSpecializeArgs*);
};

class CoreTypeProModule {
public:
    CoreTypeProModule(ApiTable* api, JNIEnv* env) : api_(api), env_(env) {}

    void preAppSpecialize(AppSpecializeArgs* args) {
        if (!api_ || !args) return;
        const uint32_t flags = api_->getFlags ? api_->getFlags(api_->impl) : 0;
        if ((flags & PROCESS_ON_DENYLIST) != 0) {
            api_->setOption(api_->impl, DLCLOSE_MODULE_LIBRARY);
            return;
        }
        std::string_view proc_name;
        const char* raw_name = nullptr;
        if (env_ && args->nice_name) {
            raw_name = env_->GetStringUTFChars(args->nice_name, nullptr);
            if (raw_name) proc_name = raw_name;
        }
        const bool skip = should_skip_process(proc_name) || !pro_engine_enabled_in_config();
        if (raw_name) {
            env_->ReleaseStringUTFChars(args->nice_name, raw_name);
        }
        if (skip) {
            api_->setOption(api_->impl, DLCLOSE_MODULE_LIBRARY);
            return;
        }
        active_ = true;
    }

    void postAppSpecialize(const AppSpecializeArgs* /*args*/) {
        if (!active_ || !api_ || !api_->pltHookRegister || !api_->pltHookCommit) return;

        struct stat st {};
        if (::stat("/system/lib64/libhwui.so", &st) != 0) {
            api_->setOption(api_->impl, DLCLOSE_MODULE_LIBRARY);
            return;
        }

        void* ft_handle = ::dlopen("libft2.so", RTLD_NOW | RTLD_NOLOAD);
        if (!ft_handle) ft_handle = ::dlopen("libft2.so", RTLD_LAZY);
        if (ft_handle) {
            auto prop_fn = reinterpret_cast<FT_Property_Set_Fn>(::dlsym(ft_handle, "FT_Property_Set"));
            g_ft_property_set.store(prop_fn, std::memory_order_release);
        }

        api_->pltHookRegister(st.st_dev, st.st_ino, "FT_New_Memory_Face",
                              reinterpret_cast<void*>(&hooked_ft_new_memory_face),
                              &g_orig_ft_new_memory_face);
        api_->pltHookRegister(st.st_dev, st.st_ino, "FT_Load_Glyph",
                              reinterpret_cast<void*>(&hooked_ft_load_glyph),
                              &g_orig_ft_load_glyph);

        if (!api_->pltHookCommit() || (!g_orig_ft_new_memory_face && !g_orig_ft_load_glyph)) {
            api_->setOption(api_->impl, DLCLOSE_MODULE_LIBRARY);
        }
    }

    void preServerSpecialize(ServerSpecializeArgs* /*args*/) {
        if (api_ && api_->setOption) {
            api_->setOption(api_->impl, DLCLOSE_MODULE_LIBRARY);
        }
    }

    void postServerSpecialize(const ServerSpecializeArgs* /*args*/) {}

private:
    ApiTable* api_;
    JNIEnv* env_;
    bool active_ = false;
};

static ModuleAbi g_abi{};

}  // namespace zygisk

extern "C" [[gnu::visibility("default")]] void zygisk_module_entry(
    zygisk::ApiTable* api_table, JNIEnv* env) {
    if (!api_table || !api_table->registerModule) return;
    static zygisk::CoreTypeProModule* instance = nullptr;
    instance = new zygisk::CoreTypeProModule(api_table, env);

    zygisk::g_abi.api_version = 4;
    zygisk::g_abi.impl = instance;
    zygisk::g_abi.preAppSpecialize = [](void* self, zygisk::AppSpecializeArgs* args) {
        static_cast<zygisk::CoreTypeProModule*>(self)->preAppSpecialize(args);
    };
    zygisk::g_abi.postAppSpecialize = [](void* self, const zygisk::AppSpecializeArgs* args) {
        static_cast<zygisk::CoreTypeProModule*>(self)->postAppSpecialize(args);
    };
    zygisk::g_abi.preServerSpecialize = [](void* self, zygisk::ServerSpecializeArgs* args) {
        static_cast<zygisk::CoreTypeProModule*>(self)->preServerSpecialize(args);
    };
    zygisk::g_abi.postServerSpecialize = [](void* self, const zygisk::ServerSpecializeArgs* args) {
        static_cast<zygisk::CoreTypeProModule*>(self)->postServerSpecialize(args);
    };

    if (!api_table->registerModule(api_table, &zygisk::g_abi)) {
        delete instance;
        instance = nullptr;
    }
}

#endif  // !CORETYPE_PRO_HOST_TEST

}  // namespace coretype_pro

#if defined(CORETYPE_PRO_HOST_TEST)
#include <cassert>
#include <cmath>
#include <cstdio>

int main() {
    using namespace coretype_pro;
    assert(compute_apple_opsz(12.0f) == 17.0f);
    assert(compute_apple_opsz(21.0f) == 21.0f);
    assert(compute_apple_opsz(34.0f) == 28.0f);
    assert(compute_apple_tracking_em(10.0f) > 0.0f);
    assert(compute_apple_tracking_em(17.0f) < -0.02f);
    assert(compute_apple_tracking_em(28.0f) > 0.0f);
    assert(kRetinaDarkenParams[1] > kRetinaDarkenParams[3]);
    assert(kRetinaDarkenParams[3] > kRetinaDarkenParams[5]);
    assert(kRetinaDarkenParams[7] == 0);
    assert(should_skip_process("system_server"));
    assert(should_skip_process("com.rifsxd.ksunext"));
    assert(should_skip_process("com.app:isolated0"));
    assert(!should_skip_process("com.android.settings"));
    assert(!should_skip_process("org.telegram.messenger"));
    std::puts("[PASS] coretype-pro-zygisk host self-test OK");
    return 0;
}
#endif
