#pragma once

// Shared by the AArch64 gateways and Rewriter::Impl::bucket. One pointer
// per bucket, not one per guest instruction. Fold high PC bits before
// discarding the two alignment bits.
#define ARTLET_A64_INDEX_BITS 20
