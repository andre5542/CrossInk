// Two-Level Segregated Fit allocator, the algorithm ESP-IDF's heap uses, so the
// simulator's X3 heap fragments the way the device's does. Simulator only; the
// vendored source (tlsf/tlsf.inc, BSD licensed, github.com/mattconte/tlsf) uses
// a non-source extension so device builds never compile it.
#ifdef SIMULATOR
#include "tlsf/tlsf.inc"
#endif
