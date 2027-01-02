#include "frame_checks.h"
#include "resolve_read.h"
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
static Chunk chunk, extra;
static unsigned pagePermissions[16]{};
const View* ViewFor(State&,uintptr_t address){
 return address>=(uintptr_t)view.base&&address-(uintptr_t)view.base<view.length?&view:nullptr;
}
Chunk* ChunkAt(State&,size_t offset){
 if (offset>=extra.offset && offset-extra.offset<extra.length) return &extra;
 return offset>=chunk.offset&&offset-chunk.offset<chunk.length?&chunk:nullptr;
}
unsigned AccessOf(State&,size_t n) {assert(!(n%4096));return pagePermissions[n/4096];}
#include "tryread.inc"
void checkPages() {
 alignas(4096) uint8_t buf[65536]{}, tmp[16384]{}, original[65536]{};
 view={buf+4096,8192,6*4096};chunk={4096,5*4096,original};
 s.base=buf;s.size=65536;
 for(unsigned i=0;i<65536;i++)original[i]=i*27+i/4096;
 const uint8_t* alias=nullptr;
 {
   // Sparse, unaligned spans. Page 4 is a hole, page 5 starts a
   // different backing. Adjacent window addresses need not be adjacent
   // in the shadows.
   extra = {24576, 8192, original+45056};
   const uint32_t spans[] = {2, 9, 86, 3, 4095, 2, 8192, 3, 16385, 100, 20480, 4096};
   const uint8_t* aliases[6]{};
   auto* src = buf+4096;
   for (unsigned flags = 0; flags < 64; ++flags) {
     for(unsigned i=0;i<6;++i) pagePermissions[i+1]=(flags>>i)&1?REX_GM_READ:REX_GM_WRITE;
     const bool ok = RexGmReadOnlyBatch(src, 24576, spans, 6, aliases);
     assert(ok == ((flags & 55) == 55));
     if (ok) for(unsigned i=0;i<6;++i) {
       assert(RexGmReadOnlyAlias(src+spans[2*i], spans[2*i+1], &alias) && alias);
       assert(aliases[i]==alias);
     }
   }
   const uint32_t split[] = {16383, 2}, backwards[] = {41, 5, 44, 3}, zero[] = {0, 0};
   assert(!RexGmReadOnlyBatch(src,24576,split,1,aliases));
   assert(!RexGmReadOnlyBatch(src,24576,backwards,2,aliases));
   assert(!RexGmReadOnlyBatch(src,24576,zero,1,aliases));
   assert(!RexGmReadOnlyBatch(src,24575,spans,6,aliases));
   assert(!RexGmReadOnlyBatch(src,24577,spans,6,aliases));
   assert(!RexGmReadOnlyBatch(src,24576,spans,0,aliases));
   assert(!RexGmReadOnlyBatch(src,24576,spans,129,aliases));
   assert(!RexGmReadOnlyBatch(src,24576,nullptr,1,aliases));
   assert(!RexGmReadOnlyBatch(src,24576,spans,1,nullptr));
   assert(!RexGmReadOnlyBatch(nullptr,24576,spans,1,aliases));
   extra.shadow=nullptr;
   assert(!RexGmReadOnlyBatch(src,24576,spans,6,aliases));
   extra={};
   assert(!RexGmReadOnlyBatch(src,24576,spans,6,aliases));
 }

 for(unsigned allowed=0;allowed<16;allowed++){
   for(unsigned i=0;i<4;i++)pagePermissions[i+1]=(allowed>>i)&1 ? REX_GM_READ : REX_GM_WRITE;
   for(unsigned off=0;off<16384;off+=13){
     for(unsigned n:{1u,256u,4096u,16384u-off}){
       if(off+n>16384)continue;
       bool readable=true;
       for(unsigned page=off/4096;page<=(off+n-1)/4096;page++)
         readable&=pagePermissions[page+1]==REX_GM_READ;
       assert(RexGmReadOnlyAlias(buf+4096+off,n,&alias));
       assert(alias==(readable?original+4096+off:nullptr));
     }
   }
 }
 pagePermissions[5]=REX_GM_READ;
 assert(!RexGmReadOnlyAlias(buf+4096+16383,2,&alias)&&!alias);
 assert(!RexGmReadOnlyAlias(buf+4096+6*4096-1,2,&alias)&&!alias);
 assert(!RexGmReadOnlyAlias(buf+65535,2,&alias)&&!alias);
 assert(!RexGmReadOnlyAlias(buf,1,&alias)&&!alias);
 pagePermissions[2]=REX_GM_NONE;
 assert(RexGmReadOnlyAlias(buf+4096+4095,2,&alias)&&!alias);
 assert(RexGmReadOnlyAlias(buf+4096,0,&alias)&&!alias);
 assert(RexGmReadOnlyAlias(buf+4096,256*1024+1,&alias)&&!alias);
 assert(!RexGmReadOnlyAlias(buf+4096,1,nullptr));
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
 assert(!RexGmReadOnlyAlias(buf+4096,1,&alias)&&!alias);
 assert(!RexGmTryCopyPages(tmp,buf+4096,16384));
 puts("PASS shadow boundaries, access, backing and locked mapping");
}
}  // namespace mock


using Checks = ng2::nx::FrameChecks;
using T = Checks::Texture;

static void sampleWindows() {
  ng2::nx::ResolveCounter stats;
  constexpr auto bytes = ng2::nx::ResolveTail::bytes + ng2::nx::ResolveTail::edge;
  for (unsigned i = 0; i < 65535; ++i) stats.add(bytes, true);
  auto full = stats.take();
  assert(full.count == 65535 && full.batches == 65535 && full.bytes == 65535 * bytes);
  std::atomic<bool> finished{};
  std::thread writer([&] {
    for (unsigned i = 0; i < 60000; ++i)
      stats.add(i % 3 ? bytes : 4096, i % 3 != 0);
    finished.store(true, std::memory_order_release);
  });
  unsigned total = 0, batches = 0;
  auto sample = [&] {
    const auto v = stats.take();
    assert(v.batches <= v.count);
    assert(v.bytes == v.batches * bytes + (v.count - v.batches) * 4096);
    total += v.count;
    batches += v.batches;
  };
  while (!finished.load(std::memory_order_acquire)) sample();
  writer.join();
  sample();
  assert(total == 60000 && batches == 40000);
}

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

static void texturePlans() {
  auto data=std::make_unique<Checks>();
  auto& q=*data;
  Checks::Producer p;
  const auto a=sample(1);
  assert(!Checks::texturePlanned(p,a.base));
  T b=a;
  // Two different pages with the same six-bit bucket, plus an
  // unrelated page. Exercise collisions and reuse of a phase slot.
  auto bucket=[](uint32_t base){return ((base>>12)*2654435769u)>>26;};
  do b.base+=4096; while(bucket(a.base)!=bucket(b.base));
  ++b.key;
  auto missed=a.base+4096;
  for(unsigned pass=1;pass<=2*Checks::interval+1;++pass) {
    q.start(p,false);
    q.beginReplay(p.pass,pass,false);
    if(pass==1) {
      q.remember(a,pass,7);
      q.remember(b,pass,7);
    }
    assert(!Checks::texturePlanned(p,missed));
    if(pass==Checks::interval+1) {
      assert(Checks::texturePlanned(p,a.base));
      assert(!q.bind(p,a.base,5,[]{return 1;},[]{}));
      assert(q.bind(p,a.base,7,[]{return 1;},[]{}));
      assert(Checks::texturePlanned(p,b.base));
      assert(q.bind(p,b.base,7,[]{return 1;},[]{}));
      assert(!q.bind(p,a.base,7,[]{return 1;},[]{}));
    } else {
      assert(!Checks::texturePlanned(p,a.base) && !Checks::texturePlanned(p,b.base));
    }
    q.endReplay();
  }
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
        const auto candidate=sampleAt(first+i);
        assert(Checks::texturePlanned(p,candidate.base));
        jobs+=bind(candidate);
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
  auto small = t;
  small.bytes = 8192;
  small.mip = small.mipBytes = 0;
  assert(small.textureRange(8192) && !small.textureRange() && !small.eligible());
  small.base += 4;
  assert(!small.textureRange(8192));
  small.base -= 4;
  small.mip = 0x1ffff000;
  small.mipBytes = 24576;
  assert(!small.textureRange(8192));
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
  sampleWindows();
  queue();
  parts();
  texturePlans();
  indexReuse();
  missedTextures();
  pressure();
  streamChecks();
  for(unsigned mode=0;mode<4;mode++)for(bool cancel:{false,true})replay(cancel,mode);
  std::printf("PASS checks, layout %zu bytes\n",sizeof(Checks));
}
