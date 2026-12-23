#include "runtime/bridge.h"
#include "runtime/cpu.h"
#include "runtime/sched_cooperative.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

using namespace d2rt;

#ifdef __vita__
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>

extern "C" {
unsigned int sceUserMainThreadStackSize = 4 * 1024 * 1024;
unsigned int _newlib_heap_size_user = 46 * 1024 * 1024;
}

static void vita_mkdir_p(const std::string& path) {
    std::string copy = path;
    for (size_t i = 1; i < copy.size(); ++i) {
        if (copy[i] == '/') {
            copy[i] = '\0';
            sceIoMkdir(copy.c_str(), 0777);
            copy[i] = '/';
        }
    }
    sceIoMkdir(copy.c_str(), 0777);
}

__attribute__((constructor))
static void vita_pre_main_trace() {
    vita_mkdir_p("ux0:data/AOE2");
    SceUID fd = sceIoOpen("ux0:data/AOE2/trace.txt",
                          SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0777);
    if (fd >= 0) {
        static const char msg[] = "constructor: pre-main Vita trace\n";
        sceIoWrite(fd, msg, sizeof(msg) - 1);
        sceIoClose(fd);
    }
}
#endif

static std::vector<uint8_t> read_file(const std::string& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file)
        return {};
    return std::vector<uint8_t>(std::istreambuf_iterator<char>(file),
                                std::istreambuf_iterator<char>());
}

static std::string basename(const std::string& path) {
    const std::string::size_type slash = path.find_last_of("\\/");
    return slash == std::string::npos ? path : path.substr(slash + 1);
}


static void aoe_stage(const char* tag) {
#ifdef __vita__
    SceUID fd = sceIoOpen("ux0:data/AOE2/stage.txt", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0777);
    if (fd >= 0) {
        sceIoWrite(fd, tag, std::strlen(tag));
        sceIoWrite(fd, "\n", 1);
        sceIoClose(fd);
    }
#else
    std::fprintf(stderr, "%s\n", tag);
#endif
}

extern "C" uintptr_t dyn86_eiptrap;
extern "C" uintptr_t dyn86_diag_regs;

int main(int argc, char** argv) {
#ifdef __vita__
    vita_mkdir_p("ux0:data/AOE2");
    setenv("WX86_ARENA", "8000000", 1);
    setenv("WX86_TRAPBASE", "06800000", 1);
    setenv("WX86_STACKBASE", "05000000", 1);
    setenv("D2_XFERTRACE", "1", 1);
    setenv("D2_NOLINK", "1", 1);
    setenv("D2_EIPTRAP", "54302c", 1);
    setenv("D2_EIPTRAP_N", "16", 1);
    dyn86_eiptrap = 0x0054302cu;
    dyn86_diag_regs = 1;
    {
        SceUID fd = sceIoOpen("ux0:data/AOE2/trace.txt", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
        if (fd >= 0) {
            const char msg[] = "step 1: entered main\n";
            sceIoWrite(fd, msg, sizeof(msg) - 1);
            sceIoClose(fd);
        }
    }
    std::freopen("ux0:data/AOE2/boot.log", "w", stderr);
    std::setvbuf(stderr, nullptr, _IONBF, 0);
    if (argc < 2) {
        argc = 2;
        static char vitaExe[] = "ux0:data/AOE2/EMPIRES2.EXE";
        static char* vitaArgv[] = {argv[0], vitaExe};
        argv = vitaArgv;
    }
#else
    if (argc != 2) {
        std::fprintf(stderr, "usage: %s <32-bit PE32 executable>\n", argv[0]);
        return 2;
    }
#endif

    const std::string path = argv[1];
    const std::vector<uint8_t> bytes = read_file(path);
    if (bytes.empty()) {
        std::fprintf(stderr, "unable to read %s\n", path.c_str());
        return 1;
    }

    Cpu* cpu = make_cpu_box86();
    if (!cpu) {
        std::fprintf(stderr, "unable to create CPU backend\n");
        return 1;
    }

    constexpr uint32_t ARENA_BASE = 0x10000000;
    constexpr uint32_t ARENA_SIZE = 64 * 1024 * 1024;
    constexpr uint32_t MAIN_STACK_TOP = 0x05100000;
    constexpr uint32_t MAIN_STACK_SIZE = 0x100000;
    constexpr uint32_t MAIN_STACK_BASE = MAIN_STACK_TOP - MAIN_STACK_SIZE;
    constexpr uint32_t MAIN_TIB = 0;

    if (!cpu->map(ARENA_BASE, ARENA_SIZE, nullptr, P_RW)) {
        std::fprintf(stderr, "unable to map guest arena\n");
        return 1;
    }
    aoe_stage("s1: before stack map");
    if (!cpu->map(MAIN_STACK_BASE, MAIN_STACK_SIZE, nullptr, P_RW)) {
        std::fprintf(stderr, "unable to map main guest stack\n");
        return 1;
    }
    aoe_stage("s2: before tib map");
    if (!cpu->map(MAIN_TIB, 0x1000, nullptr, P_RW)) {
        std::fprintf(stderr, "unable to map main guest TIB page\n");
        return 1;
    }

    Bridge bridge(cpu);
    std::string err;
    aoe_stage("s3: before add_module");
    PeImage* image = bridge.add_module(basename(path), bytes, err);
    if (!image) {
        std::fprintf(stderr, "unable to load PE32: %s\n", err.c_str());
        return 1;
    }
    aoe_stage("s4: before commit");
    if (!bridge.commit(err)) {
        std::fprintf(stderr, "unable to commit PE32: %s\n", err.c_str());
        return 1;
    }

    static uint32_t heapHandle = 1;
    static uint32_t heapNext = 0x11000000;
    static uint32_t virtualNext = 0x03000000;
    static uint32_t commandLineVa = 0;

    auto registerK32 = [&bridge](const char* name, uint32_t argc,
                                  std::function<uint32_t(Cpu&)> fn) {
        Shim shim;
        shim.argc = argc;
        shim.stdcall_cleanup = true;
        shim.tag = std::string("KERNEL32.dll!") + name;
        shim.fn = std::move(fn);
        bridge.register_shim("KERNEL32.dll", name, shim);
    };

    registerK32("GetVersion", 0, [](Cpu&) {
        std::fprintf(stderr, "stub: KERNEL32.dll!GetVersion()\n");
        std::fflush(stderr);
        std::fflush(stderr);
        return 0x04000000u;
    });
    registerK32("GetCommandLineA", 0, [](Cpu& cpu) {
        if (!commandLineVa) {
            commandLineVa = 0x04800000;
            static const char commandLine[] = "\"EMPIRES2.EXE\"";
            cpu.write(commandLineVa, commandLine, sizeof(commandLine));
        }
        std::fprintf(stderr, "stub: KERNEL32.dll!GetCommandLineA() -> 0x%08x\n", commandLineVa); std::fflush(stderr);
        return commandLineVa;
    });
    registerK32("GetStartupInfoA", 1, [](Cpu& cpu) {
        const uint32_t ptr = cpu.arg(0);
        uint32_t startupInfo[17] = {};
        startupInfo[0] = 68;
        cpu.write(ptr, startupInfo, sizeof(startupInfo));
        std::fprintf(stderr, "stub: KERNEL32.dll!GetStartupInfoA(ptr=0x%08x)\n", ptr); std::fflush(stderr);
        return 0;
    });
    registerK32("GetModuleHandleA", 1, [image](Cpu& cpu) {
        const uint32_t name = cpu.arg(0);
        const uint32_t result = name ? 0 : image->load_base();
        std::fprintf(stderr, "stub: KERNEL32.dll!GetModuleHandleA(name=0x%08x) -> 0x%08x\n", name, result); std::fflush(stderr);
        return result;
    });
    registerK32("GetProcAddress", 2, [](Cpu& cpu) {
        const uint32_t module = cpu.arg(0);
        const uint32_t name = cpu.arg(1);
        std::fprintf(stderr, "stub: KERNEL32.dll!GetProcAddress(module=0x%08x, name=0x%08x) -> 0\n", module, name); std::fflush(stderr);
        return 0;
    });
    registerK32("GetStdHandle", 1, [](Cpu& cpu) {
        const uint32_t kind = cpu.arg(0);
        uint32_t result = 0;
        if (kind == 0xfffffff6u)
            result = kind;
        else if (kind == 0xfffffff5u)
            result = kind;
        else if (kind == 0xfffffff4u)
            result = kind;
        std::fprintf(stderr, "stub: KERNEL32.dll!GetStdHandle(kind=0x%08x)\n", kind);
        std::fflush(stderr);
        std::fflush(stderr);
        return result;
    });
    registerK32("GetLastError", 0, [](Cpu&) {
        std::fprintf(stderr, "stub: KERNEL32.dll!GetLastError() -> 0\n");
        std::fflush(stderr);
        std::fflush(stderr);
        return 0;
    });
    registerK32("HeapCreate", 3, [](Cpu& cpu) {
        const uint32_t options = cpu.arg(0);
        const uint32_t initial = cpu.arg(1);
        const uint32_t maximum = cpu.arg(2);
        std::fprintf(stderr,
                     "stub: KERNEL32.dll!HeapCreate(options=0x%08x, initial=%u, max=%u) -> 0x%08x\n",
                     options, initial, maximum, heapHandle);
        return heapHandle;
    });
    registerK32("HeapAlloc", 3, [](Cpu& cpu) {
        const uint32_t heap = cpu.arg(0);
        const uint32_t flags = cpu.arg(1);
        uint32_t size = cpu.arg(2);
        if (!size)
            size = 1;
        size = (size + 15u) & ~15u;
        const uint32_t address = heapNext;
        heapNext += size;
        if (!cpu.map(address, size, nullptr, P_RW)) {
            std::fprintf(stderr,
                         "stub: KERNEL32.dll!HeapAlloc(heap=0x%08x, flags=0x%08x, size=%u) failed\n",
                         heap, flags, size);
            return 0u;
        }
        std::fprintf(stderr,
                     "stub: KERNEL32.dll!HeapAlloc(heap=0x%08x, flags=0x%08x, size=%u) -> 0x%08x\n",
                     heap, flags, size, address);
        return address;
    });
    registerK32("VirtualAlloc", 4, [](Cpu& cpu) {
        const uint32_t addressArg = cpu.arg(0);
        uint32_t size = cpu.arg(1);
        const uint32_t allocationType = cpu.arg(2);
        const uint32_t protect = cpu.arg(3);
        if (!size)
            size = 1;
        size = (size + 0xfffu) & ~0xfffu;
        const uint32_t address = addressArg ? addressArg : virtualNext;
        if (!addressArg)
            virtualNext += size;
        int prot = (protect & 0x40u) ? P_RWX : P_RW;
        if (!cpu.map(address, size, nullptr, prot)) {
            std::fprintf(stderr,
                         "stub: KERNEL32.dll!VirtualAlloc(address=0x%08x, size=%u, type=0x%08x, protect=0x%08x) failed\n",
                         addressArg, size, allocationType, protect);
            return 0u;
        }
        std::fprintf(stderr,
                     "stub: KERNEL32.dll!VirtualAlloc(address=0x%08x, size=%u, type=0x%08x, protect=0x%08x) -> 0x%08x\n",
                     addressArg, size, allocationType, protect, address);
        return address;
    });
    registerK32("InitializeCriticalSection", 1, [](Cpu& cpu) {
    const uint32_t crit = cpu.arg(0);
    uint32_t zero[6] = {};
    if (crit) cpu.write(crit, zero, sizeof(zero));
    std::fprintf(stderr, "stub: KERNEL32.dll!InitializeCriticalSection(ptr=0x%08x)\n", crit);
    return 0u;
});
registerK32("EnterCriticalSection", 1, [](Cpu& cpu) {
    const uint32_t crit = cpu.arg(0);
    std::fprintf(stderr, "stub: KERNEL32.dll!EnterCriticalSection(ptr=0x%08x)\n", crit);
    return 0u;
});
registerK32("LeaveCriticalSection", 1, [](Cpu& cpu) {
    const uint32_t crit = cpu.arg(0);
    std::fprintf(stderr, "stub: KERNEL32.dll!LeaveCriticalSection(ptr=0x%08x)\n", crit);
    return 0u;
});
registerK32("DeleteCriticalSection", 1, [](Cpu& cpu) {
    const uint32_t crit = cpu.arg(0);
    std::fprintf(stderr, "stub: KERNEL32.dll!DeleteCriticalSection(ptr=0x%08x)\n", crit);
    return 0u;
});
    registerK32("CreateEventA", 4, [](Cpu& cpu) {
    static uint32_t nextEvent = 0x00000100u;
    const uint32_t attr = cpu.arg(0);
    const uint32_t manualReset = cpu.arg(1);
    const uint32_t initialState = cpu.arg(2);
    const uint32_t name = cpu.arg(3);
    const uint32_t h = nextEvent++;
    std::fprintf(stderr, "stub: KERNEL32.dll!CreateEventA(attr=0x%08x, manual=%u, init=%u, name=0x%08x) -> 0x%08x\n",
                 attr, manualReset, initialState, name, h);
    return h;
});
    registerK32("WaitForSingleObject", 2, [](Cpu& cpu) {
    const uint32_t handle = cpu.arg(0);
    const uint32_t timeoutMs = cpu.arg(1);
    std::fprintf(stderr, "stub: KERNEL32.dll!WaitForSingleObject(handle=0x%08x, timeout=%u) -> 0\n",
                 handle, timeoutMs);
    return 0u;
});
    registerK32("SetEvent", 1, [](Cpu& cpu) {
    const uint32_t handle = cpu.arg(0);
    std::fprintf(stderr, "stub: KERNEL32.dll!SetEvent(handle=0x%08x) -> 1\n", handle);
    return 1u;
});
    registerK32("GetFileType", 1, [](Cpu& cpu) {
    const uint32_t handle = cpu.arg(0);
    std::fprintf(stderr, "stub: KERNEL32.dll!GetFileType(handle=0x%08x) -> 2\n", handle);
    return 2u;
});
registerK32("SetHandleCount", 1, [](Cpu& cpu) {
    const uint32_t count = cpu.arg(0);
    std::fprintf(stderr, "stub: KERNEL32.dll!SetHandleCount(count=%u) -> %u\n", count, count);
    return count;
});
    registerK32("GetACP", 0, [](Cpu&) {
    std::fprintf(stderr, "stub: KERNEL32.dll!GetACP() -> 1252\n");
    return 1252u;
});
    registerK32("GetCPInfo", 2, [](Cpu& cpu) {
        const uint32_t cp = cpu.arg(0);
        const uint32_t lp_cpinfo = cpu.arg(1);
        if (lp_cpinfo) {
            uint8_t cpinfo[20] = {};
            cpinfo[0] = 1;
            cpinfo[4] = '?';
            cpu.write(lp_cpinfo, cpinfo, sizeof(cpinfo));
        }
        std::fprintf(stderr, "stub: KERNEL32.dll!GetCPInfo(cp=%u, lp=0x%08x) -> 1\n", cp, lp_cpinfo); std::fflush(stderr);
        return 1u;
    });
    registerK32("GetEnvironmentStringsW", 0, [](Cpu& cpu) {
    static uint32_t envWVa = 0;
    if (!envWVa) {
        envWVa = 0x04801000u;
        static const uint16_t emptyEnvW[2] = {0, 0};
        cpu.write(envWVa, emptyEnvW, sizeof(emptyEnvW));
    }
    std::fprintf(stderr, "stub: KERNEL32.dll!GetEnvironmentStringsW() -> 0x%08x\n", envWVa); std::fflush(stderr);
    return envWVa;
});

registerK32("FreeEnvironmentStringsW", 1, [](Cpu&) {
    std::fprintf(stderr, "stub: KERNEL32.dll!FreeEnvironmentStringsW() -> 1\n"); std::fflush(stderr);
    return 1u;
});

registerK32("GetModuleFileNameA", 3, [](Cpu& cpu) {
    uint32_t outPtr = cpu.arg(1);
    uint32_t outCap = cpu.arg(2);
    if (!outPtr || outCap == 0u) {
        return 0u;
    }
    static const char kExePath[] = "C:\\AOE2\\EMPIRES2.EXE";
    uint32_t maxChars = outCap - 1u;
    uint32_t len = static_cast<uint32_t>(sizeof(kExePath) - 1u);
    if (len > maxChars) {
        len = maxChars;
    }
    if (len > 0u) {
        cpu.write(outPtr, kExePath, len);
    }
    uint8_t nul = 0u;
    cpu.write(outPtr + len, &nul, 1u);
    std::fprintf(stderr, "stub: KERNEL32.dll!GetModuleFileNameA(0x%08x, 0x%08x, %u) -> %u\n",
                 cpu.arg(0), outPtr, outCap, len);
    std::fflush(stderr);
    return len;
});

registerK32("SetUnhandledExceptionFilter", 1, [](Cpu& cpu) {
    std::fprintf(stderr, "stub: KERNEL32.dll!SetUnhandledExceptionFilter(0x%08x) -> 0\n", cpu.arg(0));
    std::fflush(stderr);
    return 0u;
});

registerK32("WideCharToMultiByte", 8, [](Cpu& cpu) {
    // stdcall args: cp, flags, lpWideCharStr, cchWideChar, lpMultiByteStr, cbMultiByte, lpDefaultChar, lpUsedDefaultChar
    uint32_t widePtr = cpu.arg(2);
    int32_t wideLen = static_cast<int32_t>(cpu.arg(3));
    uint32_t outPtr = cpu.arg(4);
    int32_t outCap = static_cast<int32_t>(cpu.arg(5));

    if (!widePtr) {
        return 0u;
    }

    // Measure wide string length (in wchar_t / uint16_t units) if cchWideChar < 0
    int count = 0;
    if (wideLen < 0) {
        uint32_t cur = widePtr;
        while (true) {
            uint16_t ch = 0;
            cpu.read(cur, &ch, sizeof(ch));
            ++count;
            cur += 2;
            if (ch == 0) break;
        }
    } else {
        count = wideLen;
    }

    if (outCap == 0 || !outPtr) {
        return static_cast<uint32_t>(count);
    }

    int toWrite = (count < outCap) ? count : outCap;
    for (int i = 0; i < toWrite; ++i) {
        uint16_t ch = 0;
        cpu.read(widePtr + static_cast<uint32_t>(i) * 2u, &ch, sizeof(ch));
        uint8_t b = (ch < 0x80u) ? static_cast<uint8_t>(ch) : static_cast<uint8_t>('?');
        cpu.write(outPtr + static_cast<uint32_t>(i), &b, 1);
    }
    return static_cast<uint32_t>(toWrite);
});
    registerK32("GetEnvironmentStrings", 0, [](Cpu& cpu) {
    static uint32_t envAVa = 0;
    if (!envAVa) {
        envAVa = 0x04801100u;
        static const char emptyEnvA[2] = {'\0', '\0'};
        cpu.write(envAVa, emptyEnvA, sizeof(emptyEnvA));
    }
    std::fprintf(stderr, "stub: KERNEL32.dll!GetEnvironmentStrings() -> 0x%08x\n", envAVa); std::fflush(stderr);
    return envAVa;
});
    registerK32("ExitProcess", 1, [&bridge](Cpu& cpu) {
        const uint32_t exitCode = cpu.arg(0);
        std::fprintf(stderr, "stub: KERNEL32.dll!ExitProcess(code=%u)\n", exitCode);
        std::fflush(stderr);
        std::fflush(stderr);
        bridge.redirect_next(bridge.sentinel());
        return 0u;
    });

    bridge.set_default_shim([](Cpu&, const std::string& tag) -> uint32_t {
        std::fprintf(stderr, "[MISSING IMPORT] %s\n", tag.c_str());
        std::fflush(stderr);
        std::fflush(stderr);
        return 0;
    });


    // Bulk stubs for unmatched EMPIRES2.EXE imports
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "ADVAPI32.dll!RegCloseKey"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("ADVAPI32.dll", "RegCloseKey", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "GDI32.dll!CreateICA"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("GDI32.dll", "CreateICA", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "GDI32.dll!GetPaletteEntries"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("GDI32.dll", "GetPaletteEntries", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "GDI32.dll!GetObjectA"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("GDI32.dll", "GetObjectA", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "GDI32.dll!GetNearestPaletteIndex"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("GDI32.dll", "GetNearestPaletteIndex", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "GDI32.dll!ResizePalette"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("GDI32.dll", "ResizePalette", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "GDI32.dll!SelectClipRgn"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("GDI32.dll", "SelectClipRgn", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "GDI32.dll!CreateRectRgn"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("GDI32.dll", "CreateRectRgn", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "GDI32.dll!GetTextMetricsA"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("GDI32.dll", "GetTextMetricsA", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "GDI32.dll!CreateFontIndirectA"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("GDI32.dll", "CreateFontIndirectA", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "IMM32.dll!ImmAssociateContext"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("IMM32.dll", "ImmAssociateContext", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "IMM32.dll!ImmCreateContext"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("IMM32.dll", "ImmCreateContext", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "IMM32.dll!ImmDestroyContext"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("IMM32.dll", "ImmDestroyContext", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "KERNEL32.dll!MapViewOfFileEx"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("KERNEL32.dll", "MapViewOfFileEx", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "KERNEL32.dll!OpenFileMappingA"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("KERNEL32.dll", "OpenFileMappingA", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "KERNEL32.dll!VirtualLock"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("KERNEL32.dll", "VirtualLock", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "KERNEL32.dll!FileTimeToSystemTime"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("KERNEL32.dll", "FileTimeToSystemTime", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "KERNEL32.dll!FindResourceA"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("KERNEL32.dll", "FindResourceA", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "KERNEL32.dll!LoadResource"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("KERNEL32.dll", "LoadResource", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "KERNEL32.dll!LockResource"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("KERNEL32.dll", "LockResource", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "KERNEL32.dll!GlobalReAlloc"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("KERNEL32.dll", "GlobalReAlloc", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "KERNEL32.dll!GlobalLock"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("KERNEL32.dll", "GlobalLock", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "KERNEL32.dll!GlobalUnlock"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("KERNEL32.dll", "GlobalUnlock", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "KERNEL32.dll!GlobalHandle"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("KERNEL32.dll", "GlobalHandle", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "KERNEL32.dll!_hread"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("KERNEL32.dll", "_hread", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "KERNEL32.dll!_lclose"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("KERNEL32.dll", "_lclose", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "KERNEL32.dll!WinExec"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("KERNEL32.dll", "WinExec", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "KERNEL32.dll!GetTempFileNameA"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("KERNEL32.dll", "GetTempFileNameA", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "KERNEL32.dll!MulDiv"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("KERNEL32.dll", "MulDiv", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "KERNEL32.dll!GetCurrentDirectoryA"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("KERNEL32.dll", "GetCurrentDirectoryA", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "KERNEL32.dll!_lread"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("KERNEL32.dll", "_lread", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "KERNEL32.dll!VirtualQueryEx"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("KERNEL32.dll", "VirtualQueryEx", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "KERNEL32.dll!DeleteFileA"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("KERNEL32.dll", "DeleteFileA", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "KERNEL32.dll!FileTimeToLocalFileTime"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("KERNEL32.dll", "FileTimeToLocalFileTime", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "KERNEL32.dll!WriteFile"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("KERNEL32.dll", "WriteFile", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "KERNEL32.dll!SetFilePointer"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("KERNEL32.dll", "SetFilePointer", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "KERNEL32.dll!FlushFileBuffers"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("KERNEL32.dll", "FlushFileBuffers", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "MSVFW32.dll!MCIWndCreateA"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("MSVFW32.dll", "MCIWndCreateA", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "USER32.dll!GetActiveWindow"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("USER32.dll", "GetActiveWindow", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "USER32.dll!SetTimer"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("USER32.dll", "SetTimer", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "USER32.dll!CharUpperA"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("USER32.dll", "CharUpperA", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "USER32.dll!GetLastActivePopup"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("USER32.dll", "GetLastActivePopup", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "USER32.dll!IsIconic"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("USER32.dll", "IsIconic", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "USER32.dll!ValidateRect"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("USER32.dll", "ValidateRect", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "USER32.dll!GetUpdateRect"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("USER32.dll", "GetUpdateRect", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "USER32.dll!FillRect"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("USER32.dll", "FillRect", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "USER32.dll!KillTimer"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("USER32.dll", "KillTimer", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "USER32.dll!GetForegroundWindow"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("USER32.dll", "GetForegroundWindow", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "USER32.dll!WinHelpA"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("USER32.dll", "WinHelpA", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "USER32.dll!SetCapture"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("USER32.dll", "SetCapture", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "USER32.dll!GetCaretBlinkTime"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("USER32.dll", "GetCaretBlinkTime", s); }
    { Shim s; s.argc = 1; s.stdcall_cleanup = true; s.tag = "USER32.dll!GetSysColor"; s.fn = [](Cpu& cpu) -> uint32_t { uint32_t idx = cpu.arg(0); return (idx == 5 || idx == 8) ? 0x00ffffffu : 0x00c0c0c0u; }; bridge.register_shim("USER32.dll", "GetSysColor", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "USER32.dll!SetSysColors"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("USER32.dll", "SetSysColors", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "USER32.dll!DrawTextA"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("USER32.dll", "DrawTextA", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "USER32.dll!DrawTextExA"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("USER32.dll", "DrawTextExA", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "USER32.dll!GetFocus"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("USER32.dll", "GetFocus", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "USER32.dll!MoveWindow"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("USER32.dll", "MoveWindow", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "USER32.dll!IsClipboardFormatAvailable"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("USER32.dll", "IsClipboardFormatAvailable", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "USER32.dll!GetWindowTextA"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("USER32.dll", "GetWindowTextA", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "USER32.dll!CloseClipboard"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("USER32.dll", "CloseClipboard", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "USER32.dll!OpenClipboard"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("USER32.dll", "OpenClipboard", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "USER32.dll!GetClipboardData"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("USER32.dll", "GetClipboardData", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "USER32.dll!InvalidateRect"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("USER32.dll", "InvalidateRect", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "USER32.dll!ReleaseCapture"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("USER32.dll", "ReleaseCapture", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "USER32.dll!GetCapture"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("USER32.dll", "GetCapture", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "USER32.dll!SetClassLongA"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("USER32.dll", "SetClassLongA", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "WINMM.dll!timeBeginPeriod"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("WINMM.dll", "timeBeginPeriod", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "WINMM.dll!timeSetEvent"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("WINMM.dll", "timeSetEvent", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "WINMM.dll!mciSendCommandA"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("WINMM.dll", "mciSendCommandA", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "WINMM.dll!mciGetErrorStringA"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("WINMM.dll", "mciGetErrorStringA", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "WINMM.dll!mixerGetNumDevs"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("WINMM.dll", "mixerGetNumDevs", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "WINMM.dll!mixerOpen"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("WINMM.dll", "mixerOpen", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "WINMM.dll!mixerGetLineInfoA"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("WINMM.dll", "mixerGetLineInfoA", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "WINMM.dll!mixerGetLineControlsA"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("WINMM.dll", "mixerGetLineControlsA", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "WINMM.dll!mixerGetControlDetailsA"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("WINMM.dll", "mixerGetControlDetailsA", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "WINMM.dll!mixerClose"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("WINMM.dll", "mixerClose", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "WINMM.dll!mixerSetControlDetails"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("WINMM.dll", "mixerSetControlDetails", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "WINMM.dll!timeKillEvent"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("WINMM.dll", "timeKillEvent", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "WINMM.dll!timeEndPeriod"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("WINMM.dll", "timeEndPeriod", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "WINMM.dll!mmioSetInfo"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("WINMM.dll", "mmioSetInfo", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "WINMM.dll!mmioSeek"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("WINMM.dll", "mmioSeek", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "WINMM.dll!mmioGetInfo"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("WINMM.dll", "mmioGetInfo", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "WINMM.dll!mmioAdvance"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("WINMM.dll", "mmioAdvance", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "WINMM.dll!mmioAscend"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("WINMM.dll", "mmioAscend", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "WINMM.dll!mmioOpenA"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("WINMM.dll", "mmioOpenA", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "WINMM.dll!mmioDescend"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("WINMM.dll", "mmioDescend", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "WINMM.dll!mmioRead"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("WINMM.dll", "mmioRead", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "WINMM.dll!mmioClose"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim("WINMM.dll", "mmioClose", s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "DPLAYX.dll!Ordinal_4"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim_ordinal("DPLAYX.dll", 4u, s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "DPLAYX.dll!Ordinal_1"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim_ordinal("DPLAYX.dll", 1u, s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "DPLAYX.dll!Ordinal_2"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim_ordinal("DPLAYX.dll", 2u, s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "WSOCK32.dll!Ordinal_115"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim_ordinal("WSOCK32.dll", 115u, s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "WSOCK32.dll!Ordinal_116"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim_ordinal("WSOCK32.dll", 116u, s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "WSOCK32.dll!Ordinal_57"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim_ordinal("WSOCK32.dll", 57u, s); }
    { Shim s; s.argc = 4; s.stdcall_cleanup = true; s.tag = "WSOCK32.dll!Ordinal_52"; s.fn = [](Cpu&) -> uint32_t { return 0u; }; bridge.register_shim_ordinal("WSOCK32.dll", 52u, s); }

    aoe_stage("s5: before link");
    std::fprintf(stderr, "dbg: linking imports\n"); std::fflush(stderr);
    if (!bridge.link(err)) {
        std::fprintf(stderr, "unable to link PE32 imports: %s\n", err.c_str());
        return 1;
    }

    constexpr uint32_t STACK_REGION = 0x05200000;
    constexpr uint32_t STACK_SIZE = 0x100000;
    constexpr uint32_t TIB_REGION = 0x05300000;

    std::fprintf(stderr, "dbg: link ok, starting scheduler\n"); std::fflush(stderr);
    CooperativeScheduler scheduler(cpu, &bridge,
                                   STACK_REGION, STACK_SIZE, TIB_REGION);
    scheduler.set_main(image->entry_va(), MAIN_STACK_TOP, MAIN_TIB);
    aoe_stage("s6: entering scheduler.run");
    std::fprintf(stderr, "dbg: scheduler.run() entered\n"); std::fflush(stderr);
    scheduler.run();
    aoe_stage("s7: scheduler.run returned");
    std::fprintf(stderr, "dbg: scheduler.run() returned EIP=0x%08x ESP=0x%08x EAX=0x%08x\n", cpu->reg(R_EIP), cpu->reg(R_ESP), cpu->reg(R_EAX)); std::fflush(stderr);

    return 0;
}
