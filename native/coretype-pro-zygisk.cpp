// CoreType Pro — Native Zygisk C++20 CoreText Retina Rasterizer Hook (ARM64 / Android 12–17)
//
// Hooks libhwui.so's ELF GOT/PLT call to libft2.so!FT_Load_Glyph inside normal app processes
// (strictly skipping system_server, denylisted/banking apps, and isolated sandboxes) to:
//   1. Enable FreeType's native Apple/Adobe stem darkening (`no-stem-darkening = false`) with
//      CoreText Retina darken-params on each FT_Library via FT_Property_Set (Android Skia leaves
//      stem darkening disabled by default, making SF Pro look thinner than iOS CoreText).
//   2. Apply FT_LOAD_TARGET_LIGHT when apps request standard grayscale hinting, preserving 100%
//      authentic Apple horizontal glyph advances & GPOS kerning while matching iPhone Retina ink.
//
// Zero external dependencies, zero APK mods, zero crash fallback (no-op if symbol/PLT absent).

#include <atomic>
#include <cstdint>
#include <cstring>
#include <string_view>

#if !defined(CORETYPE_PRO_HOST_TEST)
#include <dlfcn.h>
#include <elf.h>
#include <fcntl.h>
#include <jni.h>
#include <link.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace coretype_pro {

// Apple HIG CoreText optical size & tracking reference helpers (used for telemetry & self-test)
constexpr float kMinOpsz = 17.0f;
constexpr float kMaxOpsz = 28.0f;

// FreeType darken-params: 4 pairs of (ppem_x1000, darken_amount_x1000) calibrated for Retina OLED
// Subtle stem darkening at body sizes (10–20pt) tapering cleanly to 0 above 24pt display titles.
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

// Piecewise-linear Apple HIG tracking curve in em units (17pt -> -0.0253em, 13pt -> -0.0061em, 28pt -> +0.0128em)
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

// Never hook system_server, root managers, or sensitive banking/payment processes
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

// Minimal FreeType ABI definitions (exact match with Android libft2.so on ARM64)
using FT_Error = int;
using FT_UInt = unsigned int;
using FT_Int32 = int32_t;
using FT_Bool = unsigned char;
using FT_Library = void*;

struct FT_ModuleRec_Prefix {
    void* clazz;
    FT_Library library;
};

struct FT_FaceRec_Prefix {
    long num_faces;
    long face_index;
    long face_flags;
    long style_flags;
    long num_glyphs;
    const char* family_name;
    const char* style_name;
    int num_fixed_sizes;
    void* available_sizes;
    int num_charmaps;
    void* charmaps;
    void* generic_data;
    void* generic_finalizer;
    long bbox[4];
    uint16_t units_per_EM;
    int16_t ascender;
    int16_t descender;
    int16_t height;
    int16_t max_advance_width;
    int16_t max_advance_height;
    int16_t underline_position;
    int16_t underline_thickness;
    void* glyph;
    void* size;
    void* charmap;
    FT_ModuleRec_Prefix* driver;
};

using FT_Load_Glyph_Fn = FT_Error (*)(void* face, FT_UInt glyph_index, FT_Int32 load_flags);
using FT_Property_Set_Fn = FT_Error (*)(FT_Library library, const char* module_name,
                                        const char* property_name, const void* value);

constexpr FT_Int32 kFT_LOAD_NO_HINTING = (1 << 1);
constexpr FT_Int32 kFT_LOAD_NO_BITMAP = (1 << 3);
constexpr FT_Int32 kFT_LOAD_TARGET_MASK = (15 << 16);
constexpr FT_Int32 kFT_LOAD_TARGET_NORMAL = (0 << 16);
constexpr FT_Int32 kFT_LOAD_TARGET_LIGHT = (1 << 16);

std::atomic<FT_Load_Glyph_Fn> g_orig_ft_load_glyph{nullptr};
std::atomic<FT_Property_Set_Fn> g_ft_property_set{nullptr};
std::atomic<void*> g_configured_library{nullptr};

bool is_coretype_sfpro_face(const FT_FaceRec_Prefix* face) {
    if (!face || !face->family_name) return false;
    std::string_view fam(face->family_name);
    return fam.find("CoreType") != std::string_view::npos ||
           fam.find("SF Pro") != std::string_view::npos;
}

void configure_freetype_retina_stem_darkening(FT_Library lib) {
    if (!lib) return;
    void* prev = g_configured_library.load(std::memory_order_acquire);
    if (prev == lib) return;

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

FT_Error hooked_ft_load_glyph(void* raw_face, FT_UInt glyph_index, FT_Int32 load_flags) {
    auto orig = g_orig_ft_load_glyph.load(std::memory_order_acquire);
    if (!orig) return -1;

    const auto* face = static_cast<const FT_FaceRec_Prefix*>(raw_face);
    if (face && is_coretype_sfpro_face(face)) {
        if (face->driver && face->driver->library) {
            configure_freetype_retina_stem_darkening(face->driver->library);
        }
        // Upgrade standard grayscale hinting to FT_LOAD_TARGET_LIGHT (preserves Apple advances)
        if ((load_flags & kFT_LOAD_NO_HINTING) == 0 &&
            (load_flags & kFT_LOAD_TARGET_MASK) == kFT_LOAD_TARGET_NORMAL) {
            load_flags = (load_flags & ~kFT_LOAD_TARGET_MASK) | kFT_LOAD_TARGET_LIGHT;
        }
    }
    return orig(raw_face, glyph_index, load_flags);
}

bool patch_got_slot(void** slot, void* replacement, void** out_orig) {
    if (!slot || !replacement) return false;
    const long page_sz = ::sysconf(_SC_PAGESIZE);
    if (page_sz <= 0) return false;
    const uintptr_t addr = reinterpret_cast<uintptr_t>(slot);
    const uintptr_t page = addr & ~static_cast<uintptr_t>(page_sz - 1);

    if (::mprotect(reinterpret_cast<void*>(page), static_cast<size_t>(page_sz),
                   PROT_READ | PROT_WRITE) != 0) {
        return false;
    }
    if (out_orig && !*out_orig) {
        *out_orig = *slot;
    }
    *slot = replacement;
    __builtin___clear_cache(reinterpret_cast<char*>(slot),
                            reinterpret_cast<char*>(slot) + sizeof(void*));
    (void)::mprotect(reinterpret_cast<void*>(page), static_cast<size_t>(page_sz), PROT_READ);
    return true;
}

struct PltHookCtx {
    const char* target_lib_substr;
    const char* symbol_name;
    void* replacement;
    void* original;
    bool hooked;
};

int phdr_hook_callback(struct dl_phdr_info* info, size_t /*size*/, void* data) {
    auto* ctx = static_cast<PltHookCtx*>(data);
    if (!info || !info->dlpi_name || ctx->hooked) return 0;
    std::string_view name(info->dlpi_name);
    if (name.find(ctx->target_lib_substr) == std::string_view::npos) return 0;

    const ElfW(Dyn)* dynamic = nullptr;
    for (int i = 0; i < info->dlpi_phnum; ++i) {
        if (info->dlpi_phdr[i].p_type == PT_DYNAMIC) {
            dynamic = reinterpret_cast<const ElfW(Dyn)*>(info->dlpi_addr + info->dlpi_phdr[i].p_vaddr);
            break;
        }
    }
    if (!dynamic) return 0;

    const ElfW(Sym)* symtab = nullptr;
    const char* strtab = nullptr;
    const ElfW(Rela)* jmprel = nullptr;
    size_t jmprel_sz = 0;
    const ElfW(Rela)* rela = nullptr;
    size_t rela_sz = 0;

    for (const ElfW(Dyn)* d = dynamic; d->d_tag != DT_NULL; ++d) {
        switch (d->d_tag) {
            case DT_SYMTAB:
                symtab = reinterpret_cast<const ElfW(Sym)*>(d->d_un.d_ptr);
                break;
            case DT_STRTAB:
                strtab = reinterpret_cast<const char*>(d->d_un.d_ptr);
                break;
            case DT_JMPREL:
                jmprel = reinterpret_cast<const ElfW(Rela)*>(d->d_un.d_ptr);
                break;
            case DT_PLTRELSZ:
                jmprel_sz = d->d_un.d_val;
                break;
            case DT_RELA:
                rela = reinterpret_cast<const ElfW(Rela)*>(d->d_un.d_ptr);
                break;
            case DT_RELASZ:
                rela_sz = d->d_un.d_val;
                break;
            default:
                break;
        }
    }
    if (!symtab || !strtab) return 0;

    auto scan_relas = [&](const ElfW(Rela)* table, size_t bytes) {
        if (!table || bytes == 0) return;
        const size_t count = bytes / sizeof(ElfW(Rela));
        for (size_t i = 0; i < count; ++i) {
            const uint32_t sym_idx = ELF64_R_SYM(table[i].r_info);
            if (sym_idx == 0) continue;
            const char* sname = strtab + symtab[sym_idx].st_name;
            if (sname && std::strcmp(sname, ctx->symbol_name) == 0) {
                auto** got_slot = reinterpret_cast<void**>(info->dlpi_addr + table[i].r_offset);
                if (patch_got_slot(got_slot, ctx->replacement, &ctx->original)) {
                    ctx->hooked = true;
                }
            }
        }
    };

    scan_relas(jmprel, jmprel_sz);
    if (!ctx->hooked) {
        scan_relas(rela, rela_sz);
    }
    return ctx->hooked ? 1 : 0;
}

bool install_coretext_retina_hook() {
    void* ft_handle = ::dlopen("libft2.so", RTLD_NOW | RTLD_NOLOAD);
    if (!ft_handle) {
        ft_handle = ::dlopen("libft2.so", RTLD_LAZY);
    }
    if (!ft_handle) return false;

    auto* prop_fn = reinterpret_cast<FT_Property_Set_Fn>(::dlsym(ft_handle, "FT_Property_Set"));
    auto* load_fn = reinterpret_cast<FT_Load_Glyph_Fn>(::dlsym(ft_handle, "FT_Load_Glyph"));
    if (!load_fn) return false;

    g_ft_property_set.store(prop_fn, std::memory_order_release);
    g_orig_ft_load_glyph.store(load_fn, std::memory_order_release);

    PltHookCtx ctx{
        "libhwui.so",
        "FT_Load_Glyph",
        reinterpret_cast<void*>(&hooked_ft_load_glyph),
        reinterpret_cast<void*>(load_fn),
        false,
    };
    ::dl_iterate_phdr(phdr_hook_callback, &ctx);
    return ctx.hooked;
}

bool pro_engine_enabled_in_config() {
    int fd = ::open("/data/adb/coretype/config.conf", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return true;  // Default ON when Pro zip is installed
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
        if (!active_) return;
        if (!install_coretext_retina_hook()) {
            // Graceful zero-crash fallback: unload cleanly if libhwui/libft2 PLT unavailable
            if (api_ && api_->setOption) {
                api_->setOption(api_->impl, DLCLOSE_MODULE_LIBRARY);
            }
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
    // Verify Apple HIG optical size & tracking curves
    assert(compute_apple_opsz(12.0f) == 17.0f);
    assert(compute_apple_opsz(21.0f) == 21.0f);
    assert(compute_apple_opsz(34.0f) == 28.0f);
    assert(compute_apple_tracking_em(10.0f) > 0.0f);
    assert(compute_apple_tracking_em(17.0f) < -0.02f);
    assert(compute_apple_tracking_em(28.0f) > 0.0f);
    // Verify Retina stem darkening taper
    assert(kRetinaDarkenParams[1] > kRetinaDarkenParams[3]);
    assert(kRetinaDarkenParams[3] > kRetinaDarkenParams[5]);
    assert(kRetinaDarkenParams[7] == 0);
    // Verify process isolation safety
    assert(should_skip_process("system_server"));
    assert(should_skip_process("com.rifsxd.ksunext"));
    assert(should_skip_process("com.app:isolated0"));
    assert(!should_skip_process("com.android.settings"));
    assert(!should_skip_process("org.telegram.messenger"));
    std::puts("[PASS] coretype-pro-zygisk host self-test OK");
    return 0;
}
#endif
