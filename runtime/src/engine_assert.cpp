// The engine's own assertion (v1.29: sub_00062F18): it formats a message into a buffer of its stack and then writes 0x0DEADCA7 to
// address 0 on purpose. The message goes to the log first, so that the stop says why.
#include "runtime.h"
#include <Windows.h>
#include <string>

PPU_FUNC(orig_00062F18); PPU_FUNC(sub_00062F18);
PPU_FUNC(sub_00062F18) { // (?, format, arguments...)
    // An argument may be a number that merely looks like an address, so a text is read only from committed guest memory.
    auto text = [](u32 a) -> std::string {
        if (a < 0x10000 || a >= 0xF0000000u) return {};
        MEMORY_BASIC_INFORMATION m; if (!VirtualQuery(g_mem + a, &m, sizeof m) || m.State != MEM_COMMIT || (m.Protect & PAGE_GUARD)) return {};
        std::string s; for (int k = 0; k < 300; k++) { const char c = (char)g_mem[a + k]; if (!c) break; s += (c >= 32 && c < 127) ? c : '?'; } return s;
    };
    std::string args; for (int r = 5; r <= 8; r++) { const std::string s = text((u32)ctx.r[r]); char b[32]; snprintf(b, sizeof b, " %08X", (u32)ctx.r[r]); args += b; if (s.size() >= 2) args += " \"" + s + "\""; }
    // The stop that follows loses the buffered tail of the log, so the message also goes to the error stream at once.
    fprintf(stderr, "engine assertion: \"%s\" (r3 %08X) caller %08X args%s\n", text((u32)ctx.r[4]).c_str(), (u32)ctx.r[3], (u32)ctx.lr, args.c_str()); fflush(stderr);
    kz_log("engine assertion: \"%s\" (r3 %08X) args%s", text((u32)ctx.r[4]).c_str(), (u32)ctx.r[3], args.c_str());
    orig_00062F18(ctx, base);
}
