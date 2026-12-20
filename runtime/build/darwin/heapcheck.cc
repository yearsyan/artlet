// SPDX-License-Identifier: Apache-2.0
#include <sys/mman.h>
#include <unistd.h>
#include <cstdio>
#include <cstdlib>
#include <string>
#include "base/heap_reference.h"
#include "base/mem_map.h"
#include "mirror/object_reference.h"
#include "stack_reference.h"
#include "lock_word-inl.h"

struct alignas(8) Cell { uint64_t stamp; art::mirror::HeapReference<Cell> next; };
// Keep intentional negative cases out of macOS's crash reporter.
[[noreturn]] static void OnCheckFailure(const char*) { std::_Exit(78); }
int main(int argc, char** argv) {
  art::InitLogging(argv, argc == 2 ? OnCheckFailure : android::base::DefaultAborter);
  art::MemMap::Init();
  const auto base = art::HeapReferenceBase();
  const auto page = art::MemMap::GetPageSize();
  CHECK_GT(base,UINT32_MAX);
  CHECK_EQ(page,static_cast<size_t>(getpagesize()));
  CHECK_EQ(art::HeapReferencePageSize(),page);
  if (argc == 2 && std::string(argv[1])=="--bad-ref") {
    art::EncodeHeapReference(reinterpret_cast<void*>(base+art::kHeapReferenceWindowSize));
    return 2;
  }
  std::string error;
  auto alloc=[&](size_t size){
    auto m=art::MemMap::MapAnonymous("java-like",size,PROT_READ|PROT_WRITE,true,&error);
    CHECK(m.IsValid()) << error;
    CHECK_GE(reinterpret_cast<uintptr_t>(m.Begin()),base+page);
    CHECK_LE(reinterpret_cast<uintptr_t>(m.End()),base+art::kHeapReferenceWindowSize);
    return m;
  };
  constexpr size_t mb=1024*1024;
  {
    auto a=alloc(64*mb), b=alloc(512*mb), c=alloc(512*mb);
    auto* x = new (a.Begin()) Cell{0x147,{}};
    auto* y = new (b.Begin()) Cell{0x264,{}};
    auto* z = new (c.End()-sizeof(Cell)) Cell{0x387,{}};
    x->next.Assign(y);
    art::StackReference<Cell> stack;
    stack.Assign(x);
    CHECK_EQ(stack.AsMirrorPtr()->next.AsMirrorPtr()->stamp,0x264u);
    CHECK_EQ(stack.AsVRegValue(),reinterpret_cast<uintptr_t>(x)-base);
    x->next.Assign<true>(z);
    CHECK_EQ(x->next.AsMirrorPtr<true>()->stamp,0x387u);
    auto word=art::LockWord::FromForwardingAddress(reinterpret_cast<uintptr_t>(z));
    CHECK_EQ(word.ForwardingAddress(),reinterpret_cast<uintptr_t>(z));
    x->next.Clear();
    CHECK(x->next.IsNull());
    CHECK(x->next.AsMirrorPtr()==nullptr);
    printf("HIGH_HEAP base=%p page=%zu from=%p to=%p offset=0x%x forward=%p\n",
      (void*)base,page,x,z,stack.AsVRegValue(),(void*)word.ForwardingAddress());
  }
  {
    auto window=alloc(art::kHeapReferenceWindowSize-page);
    CHECK_EQ(reinterpret_cast<uintptr_t>(window.Begin()),base+page);
    auto* last=new (window.End()-sizeof(Cell)) Cell{0x891,{}};
    auto r=art::mirror::CompressedReference<Cell>::FromMirrorPtr(last);
    CHECK_EQ(r.AsMirrorPtr()->stamp,0x891u);
    CHECK_EQ(r.AsVRegValue(),uint32_t(0u-sizeof(Cell)));
    printf("HEAP_PASS final_offset=0x%x vm=false gc=false\n",r.AsVRegValue());
  }
  art::MemMap::Shutdown();
}
