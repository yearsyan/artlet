// SPDX-License-Identifier: Apache-2.0
#include <unistd.h>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>
#include "base/logging.h"
#include "base/mem_map.h"
#include "dex/art_dex_file_loader.h"
#include "dex/dex_file.h"

int main(int argc, char** argv) {
  if (argc < 2) return 2;
  art::InitLogging(argv, android::base::DefaultAborter);
  art::MemMap::Init();
  printf("host_page=%d art_page=%zu\n",getpagesize(),art::MemMap::GetPageSize());
  if (art::MemMap::GetPageSize() != static_cast<size_t>(getpagesize())) return 3;
  size_t classes=0, files=0;
  for(int i=1; i<argc; ++i) {
    std::vector<std::unique_ptr<const art::DexFile>> dex;
    std::string error;
    if(!art::ArtDexFileLoader(argv[i]).Open(std::string(argv[i]),true,true,false,&error,&dex) || dex.empty()){
      fprintf(stderr,"REJECT %s %s\n",argv[i],error.c_str());
      return 1;
    }
    for(auto& f : dex) {
      printf("VERIFIED %s classes=%u bytes=%zu\n",f->GetLocation().c_str(),f->NumClassDefs(),f->Size());
      ++files; classes+=f->NumClassDefs();
    }
  }
  art::MemMap::Shutdown();
  printf("DEX_VERIFY_PASS files=%zu classes=%zu vm_execution=false\n", files,classes);
}
