// kernel32_filemapping.cpp -- see kernel32_filemapping.h.
#include "kernel32_filemapping.h"
#include "runtime/bridge.h"
#include "runtime/cpu.h"
#include "runtime/rt_host.h"
#include "runtime/guest_files.h"        // WxFMap, wx86_file_maps(), wx86_fmap_next_id()
#include "runtime/io_stat.h"            // io_gil_on() : D2_IOGIL knob
#include "runtime/gil.h"                // gil::lock/unlock : card read without the GIL
#include "runtime/guest_region.h"       // full wx86::GuestRegion (alloc/free/size_of)
#include "runtime/win32_shims_memory.h" // wx86_gzero
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <cstring>         // memset (short read in MapViewOfFile)
#include <functional>
#include <map>
#include <string>
#include <vector>
#include <sys/stat.h>
using namespace d2rt;

// Progress file on console, stdout off it (same declaration as midi_player.cpp).
extern "C" void wx86_vita_progress_c(const char* msg);

using FMap = WxFMap;   // engine (guest_files.h); same alias as tools/rt_boot.cpp's own
// Separate reference to the SAME underlying engine table as tools/rt_boot.cpp's
// own g_fmaps (still needed there too, e.g. CloseHandle in kernel32_files.cpp) --
// wx86_file_maps() always returns the one true table.
static std::map<uint32_t,FMap>& g_fmaps = wx86_file_maps();

// ALIAS: the implementation lives in the engine (win32_shims_memory.h,
// wx86_gzero). It's the Win32 guarantee behind HEAP_ZERO_MEMORY /
// LMEM_ZEROINIT / MEM_COMMIT, and the other port carried the same copy.
static void gzero(Cpu& c, uint32_t va, uint32_t n){ wx86_gzero(c,va,n); }

void kernel32_filemapping_install(Bridge& br){
    bool trace = getenv("TRACE")!=nullptr;
    auto K=[&](const char* name,uint32_t ac,std::function<uint32_t(Cpu&)> fn){
        std::string tag=std::string("KERNEL32.dll!")+name;
        Shim s; s.argc=ac; s.stdcall_cleanup=true; s.tag=tag;
        if(trace||getenv("TRACEAFTER"))   // wrapper only when tracing can ever fire — else register the bare fn (one less std::function hop per call)
            s.fn=[fn,tag,trace](Cpu&c)->uint32_t{ uint32_t r=fn(c); if(trace||g_traceOn) std::printf("    %3d %-40s -> 0x%08x\n",++g_calls,tag.c_str(),r); return r; };
        else s.fn=std::move(fn);
        br.register_shim("KERNEL32.dll",name,s);
    };
    // Real file mapping for the CLASSIC in-Game.exe checkrevision (which
    // memory-maps the game executables to hash them). NOT the lockdown DLL:
    // it imports none of these functions. CreateFileMapping(hFile,...) records the
    // source path; MapViewOfFile reads the file into a guest buffer and returns
    // its address. hFile==INVALID_HANDLE_VALUE (0xFFFFFFFF) = pagefile-backed
    // (anonymous) mapping -> zeroed buffer of the requested size.
    K("CreateFileMappingA",6,[](Cpu&c){ uint32_t hFile=c.arg(0);
        uint32_t szLo=c.arg(4);
        FMap m; m.view=0;
        if(hFile!=0xFFFFFFFFu){ auto it=g_filePathByH.find(hFile);
            if(it!=g_filePathByH.end()){ m.path=it->second;
                struct stat st; m.size=(stat(m.path.c_str(),&st)==0)?(uint32_t)st.st_size:szLo; }
            else { set_lasterr(c,6); return 0u; } }        // bad handle
        else { m.size=szLo; }                              // anonymous
        uint32_t h=wx86_fmap_next_id(); g_fmaps[h]=m; set_lasterr(c,0);
        if(env_filelog()) std::fprintf(stderr,"    [CreateFileMapping] h=0x%08x path=%s size=%u\n",h,m.path.c_str(),m.size);
        return h; });
    K("CreateFileMappingW",6,[](Cpu&c){ uint32_t hFile=c.arg(0),szLo=c.arg(4);
        FMap m; m.view=0; if(hFile!=0xFFFFFFFFu){ auto it=g_filePathByH.find(hFile);
            if(it!=g_filePathByH.end()){ m.path=it->second; struct stat st;
                m.size=(stat(m.path.c_str(),&st)==0)?(uint32_t)st.st_size:szLo; } else { set_lasterr(c,6); return 0u; } }
        else m.size=szLo;
        uint32_t h=wx86_fmap_next_id(); g_fmaps[h]=m; set_lasterr(c,0); return h; });
    K("MapViewOfFile",5,[](Cpu&c)->uint32_t{ uint32_t h=c.arg(0);
        auto it=g_fmaps.find(h); if(it==g_fmaps.end()){ set_lasterr(c,6); return 0u; }
        FMap& m=it->second;
        uint64_t off=((uint64_t)c.arg(2)<<32)|c.arg(3); uint32_t want=c.arg(4);
        uint32_t sz = want ? want : (m.size>(uint32_t)off ? m.size-(uint32_t)off : 0);
        if(!sz) sz=0x1000;
        const uint64_t t0=rt_now_us();
        uint32_t buf=d2_valloc(sz); if(!buf){ set_lasterr(c,8); return 0u; }
        ++g_fmapN; g_fmapB+=sz;
        uint64_t tRead=0, tCopy=0; size_t got=0; bool gilFree=false;
        if(!m.path.empty()){
            FILE* fp=std::fopen(m.path.c_str(),"rb");           // g_filePathByH stores the resolved host path
            if(fp){ // 256 KiB stdio buffer, as CreateFileA uses: with the default
                    // small buffer the 73 MB graphics.drs was read in tiny card
                    // requests (3.6 MB/s, 20 s at boot).
                    setvbuf(fp,nullptr,_IOFBF,256*1024);
                if(off) std::fseek(fp,(long)off,SEEK_SET);
                // Straight into the guest view when the backend has a host
                // pointer: ONE copy, not two (file -> host scratch -> arena).
                // AoE's DRS opener (`FUN_0045d020`) maps the WHOLE archive and
                // keeps the view for the session, so this reads 17-27 MB each
                // time; halving the copies halves the stall.
                void* hp = sz ? c.hostptr(buf, sz) : nullptr;
                // D2_MAPBLK=<bytes>: read the archive in fixed blocks instead of
                // one request. The two big archives cost 11.7 s at 3.8 MB/s and
                // neither 256 KiB nor one 16.9 MB call changed that, so the card
                // is asked what block size it likes: 64 K, 256 K, 1 M, 4 M.
                // Unset/0 = one read, exactly as before.
                uint32_t blk=0;
                { const char* e=getenv("D2_MAPBLK"); if(e){ long v=strtol(e,nullptr,0);
                    if(v>=4096 && v<=33554432) blk=(uint32_t)v; } }
                const uint64_t tr0=rt_now_us();
                if(hp){
                    c.invalidate_code(buf, sz);              // same barrier as c.write()
                    // D2_IOGIL: the card read runs with the GIL released, like
                    // ReadFile's ra_raw. The destination was just allocated for
                    // this view and no other thread can see it yet, so nothing
                    // shared is touched while the GIL is down. Other guest
                    // threads (audio, render) keep running instead of queueing
                    // behind a 4-7 s copy.
                    const bool rel = io_gil_on();
                    if(rel){ gil::assert_held(); gil::unlock(); }
                    if(blk){
                        uint8_t* d=(uint8_t*)hp; uint32_t done=0;
                        while(done<sz){
                            const uint32_t n=(sz-done<blk)?(sz-done):blk;
                            const size_t r=std::fread(d+done,1,n,fp);
                            got+=r;
                            if(r<n){ memset(d+done+r,0,n-r); break; }  // short read: rest of the view stays zeroed
                            done+=n;
                        }
                    } else got=std::fread(hp,1,sz,fp);
                    if(rel){ gil::lock(); gilFree=true; }
                    if(got<sz) memset((uint8_t*)hp+got,0,sz-got);   // short read: rest of the view stays zeroed
                } else {
                    // No host view (backend without a stable mapping): one
                    // 256 KiB block at a time, as before.
                    uint32_t chunk=262144u;
                    { const char* e=getenv("D2_FILEMAPCHUNK"); if(e){ long v=strtol(e,nullptr,0);
                        if(v>=4096 && v<=1048576) chunk=(uint32_t)v; } }
                    std::vector<uint8_t> b(chunk,0);
                    uint32_t done=0;
                    while(done<sz){
                        const uint32_t n=(sz-done<chunk)?(sz-done):chunk;
                        const size_t r=std::fread(b.data(),1,n,fp);
                        got+=r;
                        if(r<n) memset(b.data()+r,0,n-r);     // short read: the rest of the view stays zeroed
                        c.write(buf+done,b.data(),n);
                        done+=n;
                        if(r<n) break;
                    }
                }
                tRead=rt_now_us()-tr0;
                std::fclose(fp);
                if(env_filelog()) std::fprintf(stderr,"    [MapViewOfFile] h=0x%08x -> 0x%08x sz=%u read=%zu\n",h,buf,sz,got); }
            else gzero(c,buf,sz);
        } else gzero(c,buf,sz);
        { const uint64_t t1=rt_now_us(); tCopy=t1-t0-(tRead?tRead:0); (void)tCopy; }
        // A mapping copies the whole file and holds the GIL while it does:
        // the 14 s stall of run 0.2.3+56796977b5d2 was this shim (blocs froze
        // at 1420, resumed at 1705). Reported only above 250 ms, bounded to 8
        // lines, so the next log says which file costs the seconds.
        { const uint64_t dt=rt_now_us()-t0;
          // With D2_MAPBLK set, every map prints one line with its speed, so two
          // boots with different block sizes compare directly.
          uint32_t blkLog=0;
          { const char* e=getenv("D2_MAPBLK"); if(e){ long v=strtol(e,nullptr,0);
              if(v>=4096 && v<=33554432) blkLog=(uint32_t)v; } }
          if(dt>=250000 || blkLog){ static int slow=0; if(slow<12 || blkLog){ ++slow;
              const char* base=m.path.c_str(); const char* sl=std::strrchr(base,'/');
              char m2[320]; std::snprintf(m2,sizeof m2,
                  "map: MapViewOfFile sz=%u en %llu ms (lecture %llu ms, gil=%s) %llu Kio/s file=%s%s%u",
                  sz, (unsigned long long)(dt/1000ull),
                  (unsigned long long)(tRead/1000ull),
                  gilFree?"relache":"tenu",
                  (unsigned long long)(((uint64_t)sz*1000000ull)/((dt?dt:1)*1024ull)),
                  sl?sl+1:base, blkLog?" blk=":"", blkLog);
              wx86_vita_progress_c(m2); } } }
        m.view=buf; return buf; });
    // A mapped view held forever is an arena leak on long sessions. Well-behaved
    // Win32 code never touches a view after UnmapViewOfFile — return it to the arena.
    K("UnmapViewOfFile",1,[](Cpu&c){ uint32_t a=c.arg(0);
        uint32_t bs=g_vaA.size_of(a);
        if(bs && g_vaA.free(a)){ ++g_unmapN; g_unmapB+=bs; return 1u; }
        bs=g_va2.size_of(a);
        if(bs && g_va2.free(a)){ ++g_unmapN; g_unmapB+=bs; }
        return 1u; });
}
