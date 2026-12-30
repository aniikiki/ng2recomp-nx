#include "frame_checks.h"
#include <cassert>
#include <thread>
#include <memory>
#include <algorithm>
#include <cstdio>
#include <mutex>
#include <cstring>

namespace mock {
using std::size_t;
static constexpr unsigned kPageSize=0x1000;
enum { REX_GM_NONE=0,REX_GM_READ=1,REX_GM_WRITE=3 };
struct Chunk {size_t offset,length;void* shadow;};
struct View {uint8_t*base;size_t offset,length;};
struct State {std::mutex mutex;uint8_t*base;size_t size;};
static State s;
static State& S(){return s;}
static View view;
static Chunk chunk;
static unsigned pagePermissions[16]{};
const View* ViewFor(State&,uintptr_t address){
 return address>=(uintptr_t)view.base&&address-(uintptr_t)view.base<view.length?&view:nullptr;
}
Chunk* ChunkAt(State&,size_t offset){
 return offset>=chunk.offset&&offset-chunk.offset<chunk.length?&chunk:nullptr;
}
unsigned AccessOf(State&,size_t n) {assert(!(n%4096));return pagePermissions[n/4096];}
#include "tryread.inc"
void checkPages() {
 alignas(4096) uint8_t buf[65536]{}, tmp[16384]{}, original[65536]{};
 view={buf+4096,8192,6*4096};chunk={4096,5*4096,original};
 s.base=buf;s.size=65536;
 for(unsigned i=0;i<65536;i++)original[i]=i*27+i/4096;
 for(unsigned i=0;i<16;i++)pagePermissions[i]=i%2?REX_GM_READ:REX_GM_WRITE;
 assert(RexGmTryCopyPages(tmp,buf+4096,16384));
 assert(!memcmp(tmp,original+4096,16384));
 assert(!RexGmTryCopyPages(tmp,buf,4096));
 assert(!RexGmTryCopyPages(tmp,buf+8192,16384));
 assert(!RexGmTryCopyPages(tmp,buf+4097,4096));
 assert(!RexGmTryCopyPages(tmp,buf+4096,4097));
 assert(!RexGmTryCopyPages(tmp,buf+4096,20480));
 pagePermissions[2]=0;assert(!RexGmTryCopyPages(tmp,buf+4096,8192));pagePermissions[2]=1;
 std::unique_lock guard(s.mutex);
 std::thread worker([&]{assert(!RexGmTryCopyPages(tmp,buf+4096,16384));});
 worker.join();guard.unlock();
 chunk.shadow=nullptr;
 assert(!RexGmTryCopyPages(tmp,buf+4096,16384));
 puts("PASS shadow boundaries, access, backing and locked mapping");
}
}  // namespace mock


using Checks = ng2::nx::FrameChecks;
using T = Checks::Texture;

static void queue() {
  ng2::nx::CheckQueue<unsigned,32> q;
  for (unsigned n=0; n<15; ++n) {
    for(unsigned i=0;i<32;++i) assert(q.push(i));
    assert(!q.push(1234567));
    for(unsigned i=0;i<32;++i) {unsigned j;assert(q.pop(j)&&j==i);}
    assert(q.empty());
  }
  std::thread writer([&] {
    for (unsigned i=0;i<600000;++i) while (!q.push(i)) std::this_thread::yield();
  });
  for(unsigned i=0;i<600000;++i) {
    unsigned j;
    while (!q.pop(j)) std::this_thread::yield();
    assert(i==j);
  }
  writer.join();
}

static T sample(unsigned i) {
  return {41u+i,172u+i,0x1000000+4096u*32*i,65536,0x14000000+65536*i,16384};
}

static void parts() {
  auto t=sample(1);
  constexpr uint64_t image=0x12345678u, levels=0xabcdef09u;
  t.bytes=t.mipBytes=Checks::limit;
  t.hash=image^(levels*0x9E3779B97F4A7C15ull);
  unsigned calls=0, fail=0;
  auto read=[&](unsigned at,unsigned bytes,uint64_t& h) {
    ++calls;
    assert(bytes==Checks::limit && at==(calls==1?t.base:t.mip));
    h=calls==1?image:levels;
    return calls!=fail;
  };
  assert(t.matches(read) && calls==2);
  for (fail=1;fail<=2;++fail) {
    calls=0;
    assert(!t.matches(read) && calls==fail);
  }
  fail=0;
  calls=0;
  ++t.hash;
  assert(!t.matches(read) && calls==2);
  calls=0;
  t.mipBytes+=4096;
  assert(!t.matches(read) && !calls);
  t.mipBytes=0;
  t.bytes+=4096;
  assert(!t.matches(read) && !calls);
  t.bytes=Checks::limit;
  t.hash=image;
  assert(t.matches(read) && calls==1);
}

static void indexReuse() {
  auto data=std::make_unique<Checks>();
  auto& q=*data;
  Checks::Producer p;
  auto sampleAt=[](unsigned n) {
    auto t=sample(1);
    t.base=(1+n)*4096u;
    t.key+=n;
    return t;
  };
  auto bind=[&](T t){ return q.bind(p,t.base,7,[]{return 12;},[]{}); };
  // Reuse every hint and completion slot. After wrap an old address
  // can still name a valid index but must never select its new entry.
  for(unsigned pass=1;pass<=32;++pass) {
    q.start(p);
    q.beginReplay(p.pass,pass);
    unsigned n=pass*256;
    if(pass>Checks::interval) {
      const auto first=n-Checks::interval*256;
      unsigned jobs=0;
      for(unsigned i=0;i<256;++i) {
        assert(!bind(sampleAt(first+i+256)));
        jobs+=bind(sampleAt(first+i));
      }
      assert(jobs>200);
      while(q.help([](const auto&,auto valid){return valid();})) {}
      unsigned hits=0;
      for(unsigned i=0;i<256;++i) {
        hits+=q.lookup(sampleAt(first+i),pass,7,12);
        assert(!q.lookup(sampleAt(first+i+256),pass,7,12));
      }
      assert(hits==jobs);
    }
    for(unsigned i=0;i<256;++i)q.remember(sampleAt(n+i),pass,7);
    q.endReplay();
  }
}

static void replay(bool cancel,unsigned mode) {
  auto data=std::make_unique<Checks>();
  Checks& q=*data;
  Checks::Producer p;
  auto t=sample(1);
  const uint64_t gen=55;
  unsigned pulses=0;
  auto bind=[&](uint32_t addr, unsigned load=1) {
    return q.bind(p,addr,load,[&]{return gen;},[&]{++pulses;});
  };
  auto equal=[](const auto&,auto valid) {return valid();};
  assert(!bind(t.base));
  for (unsigned i=1;i<=9;++i) {
    q.start(p);assert(p.pass==i);
    q.beginReplay(p.pass,i+2);
    if(i==1){
      for (unsigned k=1;k<=64;++k)q.remember(sample(k),i+2,1);
    }
    if(i==9)break;
    assert(!bind(t.base));
    q.endReplay();
  }
  assert(!bind(t.base,4));
  assert(!bind(t.base+4096));
  assert(bind(t.base));assert(!bind(t.base));
  assert(!q.lookup(t,11,1,gen));
  if(mode==1) q.resolve();
  if(mode==2) {
    q.endReplay();q.start(p);
    q.beginReplay(p.pass,11);
  }
  assert(q.help([&](const auto&,auto valid) {
    assert(valid());
    if (cancel)q.endReplay();
    return mode!=3;
  }));
  assert(!q.help(equal));
  assert(q.lookup(t,11,1,gen)==(!cancel&&!mode));
  assert(!q.lookup(t,12,1,gen));
  assert(!q.lookup(t,11,2,gen));
  assert(!q.lookup(t,11,1,gen+1));
  for(unsigned k=0;k<6;++k) {
    auto w=t;
    switch (k) {
      case 0:w.key+=1;break;
      case 1:w.hash+=1;break;
      case 2:w.base+=4096;break;
      case 3:w.bytes+=4096;break;
      case 4:w.mip+=4096;break;
      case 5:w.mipBytes+=4096;break;
    }
    assert(!q.lookup(w,11,1,gen));
  }
  if (!cancel && !mode) {
    q.resolve();assert(!q.lookup(t,11,1,gen));
    ++p.boundary;
    unsigned n=0;
    for (unsigned k=2;k<=64;++k)n+=bind(sample(k).base);
    assert(n>40);assert(pulses==3);
    unsigned hits=0;
    while(q.help(equal))++hits;
    assert(n==hits);hits=0;
    for(unsigned k=2;k<=64;k++)hits+=q.lookup(sample(k),11,1,gen);
    assert(n==hits);q.endReplay();
    assert(!q.lookup(t,11,1,gen));
  }
}
int main(){
  assert(sizeof(Checks)<512*1024);
  auto t=sample(1);
  assert(t.eligible());
  t.base=0x1ffff000;assert(!t.eligible());
  t=sample(1);t.bytes=0xfffff000;assert(!t.eligible());
  t=sample(1);t.mipBytes=0xfffff000;assert(!t.eligible());
  t=sample(1);t.bytes=123;assert(!t.eligible());
  t=sample(1);t.base+=1;assert(!t.eligible());
  t=sample(1);t.mip+=1;assert(!t.eligible());
  t=sample(1);t.hash=0;assert(!t.eligible());
  mock::checkPages();
  queue();
  parts();
  indexReuse();
  for(unsigned mode=0;mode<4;mode++)for(bool cancel:{false,true})replay(cancel,mode);
  std::printf("PASS checks, layout %zu bytes\n",sizeof(Checks));
}
