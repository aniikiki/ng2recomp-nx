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
static void missedTextures() {
  auto data=std::make_unique<Checks>();
  auto& q=*data;
  Checks::Producer p;
  const auto a=sample(1), b=sample(2);
  unsigned calls=0;
  auto accept=[&](const auto&,auto valid){++calls;return valid();};
  auto signal=[]{};
  for(unsigned pass=1;pass<=33;++pass) {
    q.start(p);
    const auto logic=pass+100;
    q.beginReplay(p.pass,logic);
    if(pass>1 && pass%8==1) {
      assert(q.bind(p,a.base,4,[]{return 7;},signal));
      assert(q.bind(p,b.base,4,[]{return 7;},signal));
      assert(!q.lookup(a,logic,4,7));
      const bool missed=pass==9 || pass==25;
      if(missed)q.fallback(a,logic);
      if(pass==17)q.fallback(a,logic-1);
      if(pass==33){auto alias=a;++alias.key;q.fallback(alias,logic);}
      const unsigned before=calls;
      assert(q.help(accept,true,pass!=25));
      assert(q.help(accept,true,true));
      assert(!q.help(accept));
      assert(calls-before==2-unsigned(missed));
      assert(q.lookup(a,logic,4,7)==!missed);
      assert(q.lookup(b,logic,4,7));
      assert(q.takeSkipped()==(pass==9?a.size():0));
      assert(!q.takeSkipped());
    }
    if(pass%8==1) {q.remember(a,logic,4);q.remember(b,logic,4);}
    q.endReplay();
  }
}
static void pressure() {
  ng2::nx::ReplayPressure history;
  using C = ng2::nx::FrameChecks;
  assert(!history.begin());
  for (unsigned i=0; i<C::streamInterval; ++i) {
    history.submitted(96);
    assert(!history.begin());
  }
  history.submitted(97);
  history.readback(250000);
  assert(history.begin());
  history.readback(250001);
  for (unsigned i=0; i<C::streamInterval; ++i) {
    history.submitted(500);
    assert(!history.begin());
  }
  assert(history.begin());
  for (unsigned i=0;i<C::streamInterval;++i) history.submitted(0);
  assert(!history.begin());
  auto owner=std::make_unique<C>();
  auto& q=*owner;
  C::Producer p;
  auto s=T::primary(0x402000,676512,0x123455,42);
  auto t=sample(1);
  auto gen=[]{return 55;};
  auto wake=[]{};
  for (unsigned f=1;f<=9;f++) {
    q.start(p,f!=9);
    q.beginReplay(p.pass,100+f,f!=9);
    assert(q.streamReplay()==(f!=9));
    if (f==1) q.remember(t,101,7);
    if (f==5) q.remember(s,105,7);
    if (f!=9) q.endReplay();
  }
  assert(!q.bindStream(p,s.base,s.bytes,7,gen,wake));
  assert(q.bind(p,t.base,7,gen,wake));
  assert(q.textureQueued());
  assert(q.help([&](auto j,auto valid){return valid() && j.hint.tex==t;},true));
  assert(q.lookup(t,109,7,55));
  assert(!q.queued());
  q.endReplay();
}

static void streamChecks() {
  const auto s=T::primary(0x402000,676512,0x123455,42);
  assert(s.eligible());
  for (auto n : {0u,65532u,65537u,Checks::streamLimit+4})
    assert(!Checks::streamRange(s.base,n));
  assert(!Checks::streamRange(s.base+4,s.bytes));
  assert(!Checks::streamRange(0x1ffff000,s.bytes));
  assert(Checks::streamRange((512u<<20)-65536,65536));
  assert(s.matches([&](auto base,auto size,uint64_t& hash) {
    assert(base==s.base && size==s.bytes);
    hash=0x123454;
    return true;
  }));
  assert(!s.matches([](auto,auto,uint64_t& hash){hash=0x123451;return true;}));
  for(unsigned mode=0;mode<6;mode++) {
    auto owner=std::make_unique<Checks>();
    auto& q=*owner;
    Checks::Producer p;
    unsigned pulses=0;
    auto gen=[]{return 55;};
    auto wake=[&]{++pulses;};
    auto bind=[&]{return q.bindStream(p,s.base,s.bytes,7,gen,wake);};
    for(unsigned f=1;f<=5;f++) {
      q.start(p);q.beginReplay(p.pass,f+100);
      if(f==1) q.remember(s,101,7);
      if(f!=5){assert(!bind());q.endReplay();}
    }
    assert(!q.bind(p,s.base,7,gen,wake));
    assert(!q.bindStream(p,s.base,s.bytes+4,7,gen,wake));
    assert(!q.bindStream(p,s.base,s.bytes,8,gen,wake));
    if(mode==1) {
      assert(!q.lookup(s,105,7,55));
      assert(!bind());
      continue;
    }
    assert(bind() && !bind() && pulses==1 && q.queued());
    assert(!q.textureQueued() && !q.help([](auto,auto){return false;},true));
    assert(q.help([&](const auto& job,auto valid) {
      assert(valid() && job.hint.tex==s);
      if(mode==2) assert(!q.lookup(s,105,7,55));
      if(mode==3) q.endReplay();
      assert(valid()==(mode!=2 && mode!=3));
      return mode!=4;
    }));
    if(mode==5) q.resolve();
    assert(!q.queued());
    T changed=s;
    ++changed.key;
    assert(!q.lookup(changed,105,7,55));
    assert(!q.lookup(s,105,7,56));
    assert(!q.lookup(s,105,6,55));
    assert(!q.lookup(s,106,7,55));
    assert(q.lookup(s,105,7,55)==(mode==0));
    q.endReplay();
  }
}
int main(){
  assert(sizeof(Checks)<512*1024);
  auto t=sample(1);
  assert(t.eligible());
  for (auto bytes : {262144u, 524288u}) {
    auto big = t;
    big.bytes = bytes;
    assert(big.textureRange() && !big.eligible());
    assert(!big.matches([](auto,auto,auto&) { assert(false); return false; }));
    big.mipBytes = bytes;
    assert(big.textureRange() && !big.eligible());
    big.mip = 0x1ffff000;
    assert(!big.textureRange());
    big.mip = big.mipBytes = 0;
    assert(big.textureRange() && !big.eligible());
    big.base = 0x1ffff000;
    assert(!big.textureRange());
  }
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
  missedTextures();
  pressure();
  streamChecks();
  for(unsigned mode=0;mode<4;mode++)for(bool cancel:{false,true})replay(cancel,mode);
  std::printf("PASS checks, layout %zu bytes\n",sizeof(Checks));
}
