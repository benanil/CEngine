#ifndef SHA256_H
#define SHA256_H

#include "Include/Common.h"

// SHA-256 of a whole buffer. uses the CPU's SHA instructions when it has them, plain C otherwise
void Sha256(const void* data, u32 size, u8 out[32]);
bool Sha256_Hardware(void);

#endif
