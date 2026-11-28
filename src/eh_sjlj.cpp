// C++ exceptions, as this game's GCC-based compiler implements them: setjmp/longjmp.
//
// A function with a try block or cleanups builds a record R on its stack and stores its
// landing label in it; a throw pops R and jumps to the label with R's stack pointer. In
// the recompiled code every guest call is a C call, so the jump has to unwind the C stack
// as well. The patches analysis/gen_sjlj.py writes do that: each label store also takes a
// host setjmp keyed by R (eh_sjlj_register), and the throw's jump longjmps to it
// (eh_sjlj_throw), after which the registering C function continues at the label.
//
// Each guest thread runs on a host thread of its own (runtime/threads.cpp), and a throw
// only unwinds within its thread, so the table is per host thread.
#include "runtime.h"
#include <csetjmp>
#include <cstdio>
#include <unordered_map>

namespace {
struct Landing {
    jmp_buf jb;
    uint32_t label;
};
thread_local std::unordered_map<uint32_t, Landing>* t_records;
unsigned g_throws, g_registers;
}

extern "C" jmp_buf* eh_sjlj_register(CPU*, uint32_t record, uint32_t label) {
    if (g_registers++ < 3) LOG(LOG_OS, "[eh] landing %08X registered (record %08X)", label, record);
    if (!t_records) t_records = new std::unordered_map<uint32_t, Landing>();
    Landing& l = (*t_records)[record];
    l.label = label;
    return &l.jb;
}

extern "C" void eh_sjlj_throw(CPU* c, uint32_t record) {
    Landing* l = nullptr;
    if (t_records) {
        auto it = t_records->find(record);
        if (it != t_records->end()) l = &it->second;
    }
    if (!l) fatal("C++ throw to record %08X, which never registered a landing label (ctr=%08X)", record, c->ctr);
    if (l->label != c->ctr)
        fatal("C++ throw to record %08X: landing %08X, but it registered %08X", record, c->ctr, l->label);
    if (g_throws++ < 8) LOG(LOG_OS, "[eh] throw lands at %08X (record %08X)", l->label, record);
    GCN_LONGJMP(l->jb, 1);
}
