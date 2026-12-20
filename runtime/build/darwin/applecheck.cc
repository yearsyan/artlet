// SPDX-License-Identifier: Apache-2.0
#include <array>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <pthread.h>
#include <type_traits>
#include "arch/arm64/darwin_signal_context.h"
extern "C" int __memcmp16(const uint16_t*, const uint16_t*, size_t);
volatile sig_atomic_t delivered=0;
static void read_context(int sig, siginfo_t* info, void* ptr) {
  auto c=art::darwin::Arm64SignalContext(static_cast<ucontext_t*>(ptr)->uc_mcontext);
  if (sig==SIGUSR2 && info->si_signo==sig && c->sp && c->pc && (c->sp&15)==0) delivered=1;
}
int main(){
  std::remove_pointer_t<mcontext_t> synthetic{};
  auto ctx=art::darwin::Arm64SignalContext(&synthetic);
  for(unsigned i=0;i<31;i++) ctx->regs[i]=i+1;
  ctx->pc=0x5670;
  ctx->sp=0x1230;
  if(synthetic.__ss.__x[28]!=29 || synthetic.__ss.__fp!=30 || synthetic.__ss.__lr!=31 ||
     synthetic.__ss.__sp!=0x1230 || synthetic.__ss.__pc!=0x5670) return 1;
  struct sigaction sa{}, old{};
  sa.sa_sigaction=read_context;
  sa.sa_flags=SA_SIGINFO;
  sigemptyset(&sa.sa_mask);
  if(sigaction(SIGUSR2,&sa,&old) || pthread_kill(pthread_self(),SIGUSR2) ||
     sigaction(SIGUSR2,&old,nullptr) || !delivered) return 2;
  int cases=0;
  for(int i=0;i<4;i++) for(int j=0;j<4;j++) for(int n=0;n<=512;n++) {
    alignas(16) uint16_t a[524]{}, b[524]{};
    for(int k=0;k<n;k++) a[i+k]=b[j+k]=(k*65521u)&65535;
    if(__memcmp16(a+i,b+j,n)) return 3;
    ++cases;
    if(!n) continue;
    int k=(n%2==0)? n-1:n/2;
    a[i+k]=65535; b[j+k]=1;
    if(__memcmp16(a+i,b+j,n)<=0 || __memcmp16(b+j,a+i,n)>=0) return 4;
    cases+=2;
  }
  printf("APPLE_PASS Darwin SIGUSR2 frame, FP/LR mapping, ART __memcmp16 comparisons=%d\n",cases);
}
