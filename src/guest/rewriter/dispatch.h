#pragma once

// Shared by the AArch64 gateways and Rewriter::Impl::bucket. One pointer
// per bucket, not one per guest instruction. Fold high PC bits before
// discarding the two alignment bits.
#define ARTLET_A64_INDEX_BITS 20

// Hash the stable part of Darwin's thread pointer. Collisions only cause
// an extra resolver entry, never signal delivery on a different thread.
#define ARTLET_A64_HINT_SHIFT 14
#define ARTLET_A64_HINT_BITS 10
