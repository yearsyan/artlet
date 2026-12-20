// SPDX-License-Identifier: Apache-2.0
#include <sys/mman.h>
#include <memory>
#include <string>
#include <vector>
#include "base/heap_reference.h"
#include "base/mem_map.h"
#include "gc/accounting/space_bitmap-inl.h"
#include "gc/accounting/card_table-inl.h"
using namespace art;
using namespace art::gc::accounting;
int main(int, char** argv) {
  InitLogging(argv,android::base::DefaultAborter);
  MemMap::Init();
  {
    const size_t page=MemMap::GetPageSize();
    const auto base=HeapReferenceBase();
    std::unique_ptr<CardTable> ct(CardTable::CreateForReferenceWindow());
    std::string error;
    auto heap=MemMap::MapAnonymous("cardcheck",kHeapReferenceWindowSize-page,
                                   PROT_READ | PROT_WRITE,true,&error);
    CHECK(heap.IsValid()) << error;
    CHECK_EQ(reinterpret_cast<uintptr_t>(heap.Begin()),base+page);
    // Real ART bitmap and card scanning on the first and final 4 MiB of the window.
    // Use addresses as object tokens. No art::Runtime or mirror::Class is constructed.
    constexpr size_t region=4*1024*1024;
    size_t scanned=0, visits=0;
    for(auto* start : {heap.Begin(),heap.End()-region}) {
      auto live=SpaceBitmap<kObjectAlignment>::Create("live",start,region);
      std::vector<mirror::Object*> expected;
      for(size_t i=0;i<region/CardTable::kCardSize;i++) {
        auto* address=start+i*CardTable::kCardSize;
        ct->CheckAddrIsInCardTable(address);
        CHECK(ct->AddrFromCard(ct->CardFromAddr(address))==address);
        auto* first=reinterpret_cast<mirror::Object*>(address);
        auto* last=reinterpret_cast<mirror::Object*>(address+CardTable::kCardSize-8);
        live.Set(first);
        live.Set(last);
        CHECK(ct->IsClean(first));
        if(i%3==0) {
          ct->MarkCard(last);
          CHECK(ct->IsDirty(first));
          expected.push_back(first);
          expected.push_back(last);
        }
      }
      size_t i=0;
      size_t n=ct->Scan<true>(&live,start,start+region,[&](mirror::Object* obj) {
        CHECK_LT(i,expected.size());
        CHECK_EQ(obj,expected[i++]);
      });
      CHECK_EQ(n*2,expected.size());
      CHECK_EQ(i,expected.size());
      CHECK_EQ(ct->Scan<false>(&live,start,start+region,[](mirror::Object*){CHECK(false);}),0u);
      scanned+=n;
      visits+=i;
    }
    printf("CARDS_PASS dirty=%zu marked=%zu first=%p last=%p full_gc=false\n",
           scanned,visits,heap.Begin(),heap.End()-8);
  }
  MemMap::Shutdown();
}
