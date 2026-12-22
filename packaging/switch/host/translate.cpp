// Translate TU3 containers with NG2's XenosRecomp. Preserve all masks used by video.cpp.
#include "shader.h"
#include "shader_recompiler.h"
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>

static std::string readFile(const char* file) {
  std::ifstream in(file, std::ios::binary);
  if (!in) throw std::runtime_error(file);
  return {std::istreambuf_iterator<char>(in), {}};
}

int main(int argc, char** argv) {
  if (argc != 4) return 2;
  auto image = readFile(argv[1]);
  auto common = readFile(argv[2]);
  std::filesystem::path output(argv[3]);
  std::filesystem::create_directories(output);
  std::map<uint64_t, const uint8_t*> entries;
  size_t containers = 0;
  for (size_t i = 0; i + sizeof(ShaderContainer) <= image.size();) {
    auto* p = reinterpret_cast<const uint8_t*>(image.data() + i);
    auto* c = reinterpret_cast<const ShaderContainer*>(p);
    size_t n = size_t(c->virtualSize) + c->physicalSize;
    if ((c->flags & 0xffffff00) == 0x102a1100 && n >= sizeof(*c) && n <= image.size() - i &&
        !c->field1C && !c->field20) {
      entries.emplace(XXH3_64bits(p, n), p);
      ++containers;
      i += n;
    } else {
      i += 4;
    }
  }
  size_t ps = 0;
  std::ofstream manifest(output / "entries.txt");
  for (auto [hash, p] : entries) {
    auto r = std::make_unique<ShaderRecompiler>();
    r->recompile(p, common);
    ps += r->isPixelShader;
    auto name = fmt::format("{:016x}_{}", hash, r->isPixelShader ? "ps" : "vs");
    std::ofstream hlsl(output / (name + ".hlsl"));
    hlsl << r->out;
    if (!hlsl) return 1;
    manifest << name << " " << r->specConstantsMask;
    for (auto v : r->vertexFetchMask) manifest << " " << v;
    for (auto v : r->floatConstantMask) manifest << " " << v;
    manifest << " " << r->textureSlotMask << "\n";
  }
  std::cout << containers << " containers, " << entries.size() << " unique, "
            << entries.size() - ps << " VS, " << ps << " PS\n";
  return entries.empty() || !manifest;
}
