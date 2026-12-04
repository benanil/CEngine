#ifndef SELF_TEST_H
#define SELF_TEST_H

#include "Common.h"

#if defined(__cplusplus)
extern "C" {
#endif

bool SelfTest_Requested(int argc, char* argv[]);
bool SelfTest_Run(void);

#if defined(__cplusplus)
}
#endif

#endif
