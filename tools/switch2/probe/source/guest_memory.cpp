// The port's own Switch 2 guest memory core (sdk/src/core/guest_memory_switch2.cpp), built into the probe unchanged,
// so the probe exercises exactly what the port does: the window carved off the heap, mirrors folded, commit = zeroing.
#include "../../../../sdk/src/core/guest_memory_switch2.cpp"
