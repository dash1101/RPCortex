// Host check of the OS core logic that has no hardware in it: the command
// registry, and that the package-style app relocates against the 1.1 ABI.
#include "command.h"
#include "loader.h"
#include "elf.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/mman.h>

// registry lives in command.cpp; loader in loader.cpp
static int checks=0, fails=0;
static void ck(bool c, const char* m){checks++; if(!c){fails++; printf("  FAIL: %s\n",m);}}
static int dummy(int,char**){return 0;}

// fake SRAM + ABI for the loader half
static const uintptr_t kBase=0x30000000u; static uint8_t* g_sram; static size_t g_used;
struct Blk{uint32_t size,free;};
extern "C" {
static void* a(size_t n){n=(n+7)&~7ull; for(size_t o=0;o<g_used;){Blk*b=(Blk*)(g_sram+o); if(b->free&&b->size>=n){b->free=0;return g_sram+o+sizeof(Blk);} o+=sizeof(Blk)+b->size;} Blk*b=(Blk*)(g_sram+g_used); b->size=n;b->free=0; void*p=g_sram+g_used+sizeof(Blk); g_used+=sizeof(Blk)+n; return p;}
static void f(void*p){if(!p)return; ((Blk*)((uint8_t*)p-sizeof(Blk)))->free=1;}
}
static const char* names[]={"fw_printf","fw_millis","fw_malloc","fw_free","fw_log","rpc_register_command"};
uint32_t api_lookup(const char* n){for(auto s:names) if(!strcmp(s,n)) return 0x10000100u; return 0;}
uint32_t api_symbol_count(){return 6;}
int api_index_of(const char* n){int i=0;for(auto s:names){if(!strcmp(s,n))return i;i++;}return -1;}
uint32_t api_addr_at(uint32_t i){return i<6?0x10000100u:0;}

struct FC{FILE*f;};
static int fread_(void*c,uint32_t o,void*d,uint32_t l){FC*x=(FC*)c; if(fseek(x->f,o,SEEK_SET))return -1; return (int)fread(d,1,l,x->f);}

int main(int argc,char**argv){
    // --- registry ---
    Command c1{"alpha","a",dummy,nullptr};
    Command c2{"beta","b",dummy,(void*)0x1234};   // app-owned
    Command c3{"alpha","dup",dummy,nullptr};
    ck(cmd_register(&c1),"register a command");
    ck(cmd_register(&c2),"register an app-owned command");
    ck(!cmd_register(&c3),"a duplicate name is refused, not shadowed");
    ck(cmd_find("beta")!=nullptr,"find an app command");
    ck(cmd_count()==2,"two commands registered");
    cmd_remove_owner((void*)0x1234);
    ck(cmd_count()==1,"removing an owner sweeps only its commands");
    ck(cmd_find("beta")==nullptr,"the app command is gone");
    ck(cmd_find("alpha")!=nullptr,"the built-in survives");
    cmd_remove_owner(nullptr);
    ck(cmd_count()==1,"remove_owner(nullptr) never touches built-ins");

    // --- a lookup that is about to be CALLED is a copy, not a pointer into the table ---
    // The table compacts when a package unloads, so a pointer taken before the
    // unload can come to name a different command, and the package's own name
    // string is freed with it.
    {
        static char pkg_name[16];          // stands in for a string inside a package image
        strcpy(pkg_name,"gamma");
        static int (*gfn)(int,char**)=[](int,char**){return 7;};
        Command c4{pkg_name,"g",gfn,(void*)0x5678};
        Command c5{"delta","d",dummy,(void*)0x9abc};
        ck(cmd_register(&c4)&&cmd_register(&c5),"register two package commands");
        const Command *p=cmd_find("delta");         // the old way: a pointer into the table
        CommandRef ref;
        ck(cmd_resolve_copy("delta",&ref),"a copy of a command can be taken");
        ck(!cmd_resolve_copy("nope",&ref),"and an unknown name gives none");
        CommandRef gref;
        ck(cmd_resolve_copy("gamma",&gref),"a copy of the first package's command");
        cmd_remove_owner((void*)0x5678);            // gamma unloads; delta shifts down
        memset(pkg_name,0,sizeof(pkg_name));        // and its image is freed
        ck(p!=cmd_find("delta"),"a pointer taken before the unload no longer points at delta's entry");
        ck(!strcmp(gref.cmd.name,"gamma"),"the copy still names the command it looked up");
        ck(gref.cmd.fn==gfn && gref.cmd.owner==(void*)0x5678,"with the function and owner it had");
        ck(ref.cmd.owner==(void*)0x9abc && !strcmp(ref.cmd.name,"delta"),"and the other copy is untouched");
        ck(!cmd_resolve_copy("gamma",&gref),"a fresh lookup after the unload finds nothing");
        cmd_remove_owner((void*)0x9abc);
    }

    // --- built-ins taken back by their function (the ESP32's built-in wasm runtime) ---
    // Its app commands have no owner, so only their function names them; the
    // runtime removes them before it registers the list again.
    {
        static int (*appfn)(int,char**)=[](int,char**){return 3;};
        Command a1{"app1","a",appfn,nullptr}, a2{"app2","a",appfn,nullptr};
        uint32_t before=cmd_count();
        ck(cmd_register(&a1)&&cmd_register(&a2),"register two built-ins sharing a function");
        cmd_remove_fn(appfn);
        ck(cmd_count()==before,"remove_fn takes both back");
        ck(cmd_find("app1")==nullptr&&cmd_find("app2")==nullptr,"neither name is found");
        ck(cmd_find("alpha")!=nullptr,"a built-in with another function stays");
        ck(cmd_register(&a1),"the name can be registered again");
        cmd_remove_fn(nullptr);
        ck(cmd_find("app1")!=nullptr,"remove_fn(nullptr) removes nothing");
        cmd_remove_fn(appfn);
    }

    // --- greet.app loads against the 1.1 ABI ---
    if(argc>1){
        g_sram=(uint8_t*)mmap((void*)kBase,1<<20,PROT_READ|PROT_WRITE|PROT_EXEC,MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED_NOREPLACE,-1,0);
        loader_set_allocator(a,f);
        FILE* fp=fopen(argv[1],"rb"); fseek(fp,0,SEEK_END); uint32_t sz=ftell(fp);
        FC ctx{fp}; AppSource src{&ctx,fread_,sz};
        LoadedApp app; LoadResult rc=app_load(src,&app); fclose(fp);
        ck(rc==LOAD_OK,"the greet package loads and relocates");
        if(rc==LOAD_OK){
            ck(app.entry!=nullptr,"its app_main resolved");
            ck(app.veneers_used>0,"and it needs veneers for the ABI calls");
            printf("  greet: image=%uB veneers=%uB\n",app.image_size,app.veneers_used);
        } else printf("  load rc=%s %s\n",load_result_str(rc),app.detail);
    }
    printf("\n%d/%d passed\n",checks-fails,checks);
    return fails?1:0;
}
