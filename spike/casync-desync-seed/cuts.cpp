#include <openssl/evp.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>
#include <fstream>
#include <iterator>
#include "../../contrib/fz/src/casync/buzhash_table.inc"
static uint32_t rol32(uint32_t v,int s){s&=31;return s==0?v:(v<<s)|(v>>(32-s));}
static bool boundary(uint32_t h,uint32_t d){return d!=0 && h%d==d-1;}
static std::vector<uint64_t> oldCuts(const std::vector<uint8_t>&p,int mn,uint32_t d,int mx){
 std::vector<uint64_t> e; uint32_t h=0; uint8_t w[48]={}; int wi=0; uint64_t s=0;
 for(uint64_t i=0;i<p.size();i++){uint8_t o=w[wi],in=p[i];w[wi]=in;wi=(wi+1)%48;h=rol32(h,1)^rol32(kBuzhashTable[o],48)^kBuzhashTable[in];
  uint64_t len=i-s+1; if(len<(uint64_t)mn)continue; if(len>=(uint64_t)mx||boundary(h,d)){e.push_back(i+1);s=i+1;h=0;memset(w,0,48);wi=0;}}
 if(s<p.size())e.push_back(p.size()); return e;}
static uint64_t cutLength(const std::vector<uint8_t>&p,uint64_t st,uint64_t mn,uint64_t mx,uint32_t d){
 uint64_t rem=p.size()-st; if(rem<=mn)return rem; uint64_t lim=rem<mx?rem:mx; uint32_t h=0;
 for(int i=0;i<48;i++)h^=rol32(kBuzhashTable[p[st+mn-48+i]],48-i-1);
 if(boundary(h,d))return mn;
 for(uint64_t q=mn;q<lim;q++){h=rol32(h,1)^rol32(kBuzhashTable[p[st+q-48]],48)^kBuzhashTable[p[st+q]]; if(boundary(h,d))return q+1;}
 return lim;}
int main(int c,char**v){
 for(int a=1;a<c;a++){std::ifstream f(v[a],std::ios::binary);std::vector<uint8_t> p((std::istreambuf_iterator<char>(f)),{});
  double avg=16384; uint32_t d=uint32_t(avg/(-1.42888852e-7*avg+1.33237515));
  printf("%s disc=%u\n old:",v[a],d); for(auto x:oldCuts(p,4096,d,49152))printf(" %lu",x);
  printf("\n new:"); for(uint64_t s=0;s<p.size();){s+=cutLength(p,s,4096,49152,d);printf(" %lu",s);} printf("\n");}
}
