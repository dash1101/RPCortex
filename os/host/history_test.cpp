#include "history.h"
#include <stdio.h>
#include <string.h>
static int ck=0,f=0; static void t(bool c,const char*m){ck++;if(!c){f++;printf("  FAIL: %s\n",m);}}
int main(){
    hist_reset();
    t(hist_count()==0,"empty at start");
    t(hist_get(0)==nullptr,"nothing to recall");
    hist_add("ls"); hist_add("mem"); hist_add("ver");
    t(hist_count()==3,"three recorded");
    t(strcmp(hist_get(0),"ver")==0,"depth 0 is most recent");
    t(strcmp(hist_get(1),"mem")==0,"depth 1");
    t(strcmp(hist_get(2),"ls")==0,"depth 2 is oldest");
    t(hist_get(3)==nullptr,"past the end is null");
    hist_add("ver");
    t(hist_count()==3,"a consecutive duplicate is not stored");
    hist_add("");
    t(hist_count()==3,"an empty line is not stored");
    // wraparound: fill past capacity
    hist_reset();
    char b[16];
    for(int i=0;i<HIST_N+5;i++){ snprintf(b,sizeof(b),"c%d",i); hist_add(b); }
    t(hist_count()==HIST_N,"count caps at HIST_N");
    snprintf(b,sizeof(b),"c%d",HIST_N+4);
    t(strcmp(hist_get(0),b)==0,"most recent after wraparound is the last added");
    t(strcmp(hist_get(HIST_N-1),"c5")==0,"oldest surviving entry is correct after wraparound");
    // A remote login's ring is its own: nothing typed in one shows in another
    // or at the console.
    static HistRing a, bb;
    hist_reset(); hist_add("console-only");
    hist_ring_add(&a, "ls /secret"); hist_ring_add(&a, "ls /secret");
    hist_ring_add(&bb, "whoami");
    t(a.count==1,"a session's ring drops a repeated line too");
    t(strcmp(hist_ring_get(&a,0),"ls /secret")==0,"a session recalls its own line");
    t(strcmp(hist_ring_get(&bb,0),"whoami")==0 && hist_ring_get(&bb,1)==nullptr,"another session sees only its own");
    t(hist_count()==1 && strcmp(hist_get(0),"console-only")==0,"and the console's ring is untouched by either");
    t(hist_ring_get(nullptr,0)==nullptr,"no ring, no line");
    // A line as long as the prompt takes (RPC_SHELL_LINE_MAX - 1) comes back
    // whole: a cut one recalled with the up-arrow runs something else.
    {
        static HistRing r;
        char longl[HIST_LINE_MAX];
        memset(longl, 'x', sizeof(longl) - 1); longl[sizeof(longl) - 1] = 0;
        longl[0] = 'e'; longl[1] = 'c'; longl[2] = 'h'; longl[3] = 'o'; longl[4] = ' ';
        t(HIST_LINE_MAX >= 256, "a history line holds what the prompt takes (255)");
        hist_ring_add(&r, longl);
        t(r.count == 1 && hist_ring_get(&r, 0) && strcmp(hist_ring_get(&r, 0), longl) == 0,
          "a 255-character line comes back whole");
        // A longer one than that is not stored at all rather than cut.
        char over[HIST_LINE_MAX + 40];
        memset(over, 'y', sizeof(over) - 1); over[sizeof(over) - 1] = 0;
        hist_ring_add(&r, over);
        t(r.count == 1 && strcmp(hist_ring_get(&r, 0), longl) == 0, "a line over the limit is not stored cut");
        // Many long lines: the oldest go, the newest are whole, and the ring
        // stays within its bytes.
        for (int i = 0; i < 40; i++) { longl[5] = (char)('a' + i % 26); longl[6] = (char)('0' + i % 10); hist_ring_add(&r, longl); }
        t(r.count >= 7 && r.count <= HIST_N, "the ring keeps several long lines");
        t(hist_ring_get(&r, 0)[5] == 'a' + 39 % 26 && hist_ring_get(&r, 0)[6] == '0' + 39 % 10 &&
          strlen(hist_ring_get(&r, 0)) == HIST_LINE_MAX - 1, "the newest long line is the last added, whole");
        for (int d = 0; d < r.count; d++) {
            const char *l = hist_ring_get(&r, d);
            t(l && strlen(l) == HIST_LINE_MAX - 1 && l[5] == 'a' + (39 - d) % 26, "every kept long line is whole and in order");
        }
        t(hist_ring_get(&r, r.count) == nullptr, "and past them, nothing");
        // Short lines after long ones fill up to the line count.
        for (int i = 0; i < 30; i++) { char b2[8]; snprintf(b2, sizeof(b2), "s%d", i); hist_ring_add(&r, b2); }
        t(r.count == HIST_N && strcmp(hist_ring_get(&r, 0), "s29") == 0 && strcmp(hist_ring_get(&r, HIST_N - 1), "s14") == 0,
          "short lines: the newest HIST_N, in order");
        t(sizeof(HistRing) <= 16 * 128 + 64, "no bigger than the 16 x 128 ring it replaces");
    }
    printf("\n%d/%d passed\n",ck-f,ck); return f?1:0;
}
