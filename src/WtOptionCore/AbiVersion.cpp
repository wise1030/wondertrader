/*!
 * \file AbiVersion.cpp
 * \brief Exports the WtOptionCore ABI hash (P2/§2.8).  See WtOptionCoreVersion.h.
 */
#include "WtOptionCoreVersion.h"

extern "C" const char* wt_optioncore_abi_hash()
{
    return WT_OPTIONCORE_ABI_HASH;
}
