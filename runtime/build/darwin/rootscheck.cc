// SPDX-License-Identifier: Apache-2.0
#include <sys/mman.h>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include "base/heap_reference.h"
#include "base/mem_map.h"
#include "class_table-inl.h"
#include "jni/local_reference_table-inl.h"
#include "stack_reference.h"

using namespace art;
// Keep intentional negative cases out of macOS's crash reporter.
[[noreturn]] static void OnCheckFailure(const char*) { std::_Exit(78); }
int main(int argc, char** argv) {
  InitLogging(argv, argc == 2 ? OnCheckFailure : android::base::DefaultAborter);
  MemMap::Init();
  std::string err;
  {
    auto map=MemMap::MapAnonymous("slot-check",1024*1024,PROT_READ|PROT_WRITE,true,&err);
    CHECK(map.IsValid()) << err;
    // These are unique address tokens. No Java object layout or object access is assumed.
    auto* a=reinterpret_cast<mirror::Object*>(map.Begin());
    auto* b=reinterpret_cast<mirror::Object*>(map.Begin()+64);
    auto* c=reinterpret_cast<mirror::Class*>(map.Begin()+128);
    auto* d=reinterpret_cast<mirror::Class*>(map.Begin()+256);
    if (argc == 2 && std::string(argv[1])=="--legacy-dead") {
      jni::LrtEntry old;
      old.SetReference(reinterpret_cast<mirror::Object*>(0xdead10c0));
      return 2;
    }
    ClassTable::TableSlot slot(c,0x15u);
    CHECK_EQ(slot.Read<kWithoutReadBarrier>().Ptr(),c);
    CHECK_EQ(slot.Hash(),5u);
    struct Relocate {
      mirror::Class* next;
      void VisitRoot(mirror::CompressedReference<mirror::Object>* r) const {
        r->Assign(reinterpret_cast<mirror::Object*>(next));
      }
    };
    slot.VisitRoot(Relocate{d});
    CHECK_EQ(slot.Read<kWithoutReadBarrier>().Ptr(),d);
    CHECK_EQ(slot.Hash(),5u);
    jni::LrtEntry entry;
    for(size_t i=0;i<10000;++i) {
      entry.SetReference(a);
      CHECK_EQ(entry.GetReference().Ptr(),a);
      entry.GetRootAddress()->AddressWithoutBarrier()->Assign(b);
      CHECK_EQ(entry.GetReference().Ptr(),b);
      entry.SetDead();
      CHECK_EQ(entry.GetRootAddress()->AddressWithoutBarrier()->AsVRegValue(),0xdead10c0u);
      CHECK(!entry.IsFree() && !entry.IsSerialNumber());
      entry.SetNextFree(23);
      CHECK(entry.IsFree());
      CHECK_EQ(entry.GetNextFree(),23u);
      entry.SetSerialNumber(3);
      CHECK(entry.IsSerialNumber());
      CHECK_EQ(entry.GetSerialNumber(),3u);
    }
    printf("ROOTS_PASS hash=%u class_slot=%p changed=%p jni_slot_cycles=10000 full_jni=false\n",slot.Hash(),c,d);
  }
  MemMap::Shutdown();
}
