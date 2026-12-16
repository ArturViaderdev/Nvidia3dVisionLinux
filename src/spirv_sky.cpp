// stereo3d - skies drawn by a compute shader (see spirv_patch.h)
//
// Some engines draw the sky in a full-screen compute pass: each invocation turns its pixel position
// into a view direction and reads a cube map with it (EDF 6: sky and clouds):
//
//     uv  = float(GlobalInvocationId.x) / float(width)      ...  dir = mul(uv -> ray, View)
//     sky = textureCube(dir)
//
// The direction does not depend on the eye, so the sky came out on the screen plane in both eyes.
// Geometry infinitely far is drawn  k * width / 2  pixels to the side in each eye; here the pixel
// position the shader works with is moved the other way, so the sky it writes is the one that eye
// sees at infinity:
//
//     float(GlobalInvocationId.x)  ->  float(GlobalInvocationId.x) - k * width / 2
//
// only while params[6] > 0.5 (sky_far = 1). The image is still written at the invocation's own
// pixel (the integer id is untouched).
//
// Found as: a cube-map read whose coordinate comes from float(GlobalInvocationId.x) (and uniforms),
// not from any texture read (reflections read their direction from the G-buffer's normals), and an
// OpFDiv of that float by the image width (the same basic block).
#include <cstring>
#include <unordered_map>
#include <unordered_set>

#include "spirv_patch.h"

namespace stereo3d {

namespace {

enum : uint32_t {
  OpExtension = 10, OpMemoryModel = 14, OpEntryPoint = 15, OpCapability = 17, OpTypeBool = 20, OpTypeInt = 21,
  OpTypeFloat = 22, OpTypeVector = 23, OpTypeImage = 25, OpTypeSampledImage = 27, OpTypeStruct = 30,
  OpTypePointer = 32, OpConstant = 43, OpFunction = 54, OpFunctionEnd = 56, OpVariable = 59, OpLoad = 61,
  OpStore = 62, OpAccessChain = 65, OpInBoundsAccessChain = 66, OpDecorate = 71, OpMemberDecorate = 72,
  OpCompositeExtract = 81, OpSampledImage = 86, OpImageSampleImplicitLod = 87, OpImageSampleExplicitLod = 88,
  OpImageSampleDrefImplicitLod = 89, OpImageSampleDrefExplicitLod = 90, OpImageFetch = 95, OpImageGather = 96,
  OpImageRead = 98, OpConvertUToPtr = 120, OpConvertSToF = 111, OpConvertUToF = 112, OpFSub = 131,
  OpFMul = 133, OpFDiv = 136, OpSelect = 169, OpFOrdGreaterThan = 186, OpLabel = 248,
};
enum : uint32_t {
  CapInt64 = 11, CapPhysicalStorageBufferAddresses = 5347, AddrLogical = 0, AddrPhysicalStorageBuffer64 = 5348,
  StoragePhysicalStorageBuffer = 5349, DecBlock = 2, DecBuiltIn = 11, DecOffset = 35, MemAligned = 2,
  BuiltInGlobalInvocationId = 28, DimCube = 3,
};

void Emit(std::vector<uint32_t>& o, uint32_t op, std::initializer_list<uint32_t> a) {
  o.push_back(uint32_t((a.size() + 1) << 16) | op);
  o.insert(o.end(), a.begin(), a.end());
}

bool IsSample(uint32_t op) {
  return (op >= OpImageSampleImplicitLod && op <= 94) || op == OpImageFetch || op == OpImageGather ||
         op == 97 || op == OpImageRead;
}

}  // namespace

PatchResult PatchSkyCompute(const uint32_t* code, size_t n, uint64_t paramAddress, std::vector<uint32_t>& out,
                            std::string* log) {
  if (n < 5 || code[0] != 0x07230203) return PatchResult::Error;
  struct Inst { size_t off; uint32_t op, wc; };
  std::vector<Inst> insts;
  for (size_t i = 5; i < n;) {
    uint32_t wc = code[i] >> 16, op = code[i] & 0xFFFF;
    if (wc == 0 || i + wc > n) return PatchResult::Error;
    insts.push_back({i, op, wc});
    i += wc;
  }
  uint32_t idF32 = 0, idU32 = 0, idU64 = 0, idBool = 0, gid = 0;
  bool compute = false, hasPsbExt = false;
  std::unordered_set<uint32_t> caps, cubeImg, cubeSampled, cubeVals, types;
  std::unordered_map<uint32_t, uint32_t> constU32, builtin;
  size_t firstFunc = insts.size(), annotEnd = insts.size();
  for (size_t ii = 0; ii < insts.size(); ++ii) {
    const uint32_t* w = code + insts[ii].off;
    uint32_t op = insts[ii].op, wc = insts[ii].wc;
    if (annotEnd == insts.size() && op != OpCapability && op != OpExtension && op != 11 && op != OpMemoryModel &&
        op != OpEntryPoint && op != 16 && op != 331 && !(op >= 2 && op <= 8) && op != 330 && op != OpDecorate &&
        op != OpMemberDecorate && !(op >= 73 && op <= 75) && op != 332 && op != 5632 && op != 5633)
      annotEnd = ii;
    switch (op) {
      case OpCapability: caps.insert(w[1]); break;
      case OpExtension:
        if (!strncmp((const char*)(w + 1), "SPV_KHR_physical_storage_buffer", (wc - 1) * 4)) hasPsbExt = true;
        break;
      case OpEntryPoint:
        if (w[1] == 5) compute = true;
        break;
      case OpDecorate:
        if (wc >= 4 && w[2] == DecBuiltIn) builtin[w[1]] = w[3];
        break;
      case OpTypeInt:
        types.insert(w[1]);
        if (w[2] == 32 && !w[3] && !idU32) idU32 = w[1];
        if (w[2] == 64 && !w[3] && !idU64) idU64 = w[1];
        break;
      case OpTypeFloat:
        types.insert(w[1]);
        if (w[2] == 32 && !idF32) idF32 = w[1];
        break;
      case OpTypeBool: types.insert(w[1]); if (!idBool) idBool = w[1]; break;
      case OpTypeImage:
        types.insert(w[1]);
        if (wc >= 4 && w[3] == DimCube) cubeImg.insert(w[1]);
        break;
      case OpTypeSampledImage:
        types.insert(w[1]);
        if (cubeImg.count(w[2])) cubeSampled.insert(w[1]);
        break;
      case OpConstant:
        if (w[1] == idU32 && wc >= 4) constU32[w[2]] = w[3];
        break;
      case OpVariable:
        if (builtin.count(w[2]) && builtin[w[2]] == BuiltInGlobalInvocationId) gid = w[2];
        break;
      case OpFunction:
        if (firstFunc == insts.size()) firstFunc = ii;
        break;
      default:
        if (op >= 19 && op <= 39 && wc >= 2) types.insert(w[1]);
        break;
    }
  }
  if (!compute || !gid || !idF32 || !idU32 || cubeSampled.empty() || firstFunc == insts.size())
    return PatchResult::NoPosition;

  // the invocation's x: OpLoad of an access chain (gid, 0), or component 0 of a load of gid
  std::unordered_set<uint32_t> xPtr, gidVec, xVal;
  std::unordered_map<uint32_t, size_t> defAt, blockOf;  // id -> instruction index / basic block label
  std::unordered_map<uint32_t, uint32_t> fOfX;           // float(x) ids
  uint32_t curLabel = 0;
  std::unordered_set<uint32_t> fromX, fromTex;  // data flow
  uint32_t skyF = 0, skyS = 0;
  bool cubeFromX = false;
  for (size_t ii = firstFunc; ii < insts.size(); ++ii) {
    const uint32_t* w = code + insts[ii].off;
    uint32_t op = insts[ii].op, wc = insts[ii].wc;
    if (op == OpLabel) { curLabel = w[1]; continue; }
    if ((op == OpAccessChain || op == OpInBoundsAccessChain) && wc == 5 && w[3] == gid) {
      auto c = constU32.find(w[4]);
      if (c != constU32.end() && c->second == 0) xPtr.insert(w[2]);
      continue;
    }
    if (op == OpLoad && wc >= 4 && xPtr.count(w[3])) xVal.insert(w[2]);
    if (op == OpLoad && wc >= 4 && w[3] == gid) gidVec.insert(w[2]);
    if (op == OpCompositeExtract && wc == 5 && gidVec.count(w[3]) && w[4] == 0) xVal.insert(w[2]);
    if ((op == OpConvertUToF || op == OpConvertSToF) && wc == 4 && w[1] == idF32 && xVal.count(w[3])) {
      fOfX[w[2]] = w[2];
      fromX.insert(w[2]);
      defAt[w[2]] = ii;
      blockOf[w[2]] = curLabel;
      continue;
    }
    // result-producing instructions: (type, id, operands...)
    if (wc < 3 || !types.count(w[1]) || types.count(w[2])) continue;
    uint32_t rid = w[2];
    defAt[rid] = ii;
    blockOf[rid] = curLabel;
    if (op == OpFDiv && wc == 5 && fOfX.count(w[3]) && !skyS) {
      skyF = w[3];
      skyS = w[4];
    }
    if (op == OpSampledImage && wc >= 5 && cubeSampled.count(w[1])) cubeVals.insert(rid);
    bool x = false, tex = false;
    uint32_t first = (op == 12) ? 5 : 3;  // OpExtInst: set, instruction
    for (uint32_t k = first; k < wc; ++k) {
      x |= fromX.count(w[k]) > 0;
      tex |= fromTex.count(w[k]) > 0;
    }
    if (IsSample(op) && wc >= 5) {
      if (cubeVals.count(w[3]) && fromX.count(w[4]) && !fromTex.count(w[4])) cubeFromX = true;
      fromTex.insert(rid);
      continue;
    }
    if (x) fromX.insert(rid);
    if (tex) fromTex.insert(rid);
  }
  if (!cubeFromX || !skyF || !skyS || !defAt.count(skyS) || blockOf[skyF] != blockOf[skyS])
    return PatchResult::NoPosition;
  // the corrected value is made right after the later of F and the width; nothing between them may use F
  const size_t at = std::max(defAt[skyF], defAt[skyS]);
  for (size_t ii = defAt[skyF] + 1; ii <= at; ++ii) {
    const uint32_t* w = code + insts[ii].off;
    for (uint32_t k = 1; k < insts[ii].wc; ++k)
      if (w[k] == skyF && !(k == 2 && types.count(w[1]))) return PatchResult::NoPosition;
  }

  uint32_t bound = code[3];
  auto fresh = [&]() { return bound++; };
  const bool addU64 = !idU64, addBool = !idBool;
  if (addU64) idU64 = fresh();
  if (addBool) idBool = fresh();
  uint32_t idStruct = fresh(), idPtrStruct = fresh(), idPtrFloat = fresh(), idAddr = fresh(), idC0 = fresh(),
           idC6 = fresh(), idHalf = fresh(), idZero = fresh();
  const uint32_t f0 = fresh();  // F's own value, renamed: F becomes the corrected one

  out.clear();
  out.reserve(n + 128);
  out.insert(out.end(), code, code + 5);
  bool capsDone = false;
  for (size_t ii = 0; ii < insts.size(); ++ii) {
    const uint32_t* w = code + insts[ii].off;
    uint32_t op = insts[ii].op, wc = insts[ii].wc;
    if (!capsDone && op != OpCapability) {
      capsDone = true;
      if (!caps.count(CapPhysicalStorageBufferAddresses)) Emit(out, OpCapability, {CapPhysicalStorageBufferAddresses});
      if (!caps.count(CapInt64)) Emit(out, OpCapability, {CapInt64});
      if (!hasPsbExt) {
        const char s[] = "SPV_KHR_physical_storage_buffer";
        uint32_t words[8] = {};
        memcpy(words, s, sizeof(s));
        out.push_back((9u << 16) | OpExtension);
        out.insert(out.end(), words, words + 8);
      }
    }
    if (ii == annotEnd) {
      Emit(out, OpDecorate, {idStruct, DecBlock});
      for (uint32_t m = 0; m < 7; ++m) Emit(out, OpMemberDecorate, {idStruct, m, DecOffset, m * 4});
    }
    if (ii == firstFunc) {
      if (addU64) Emit(out, OpTypeInt, {idU64, 64, 0});
      if (addBool) Emit(out, OpTypeBool, {idBool});
      Emit(out, OpTypeStruct, {idStruct, idF32, idF32, idF32, idF32, idF32, idF32, idF32});
      Emit(out, OpTypePointer, {idPtrStruct, StoragePhysicalStorageBuffer, idStruct});
      Emit(out, OpTypePointer, {idPtrFloat, StoragePhysicalStorageBuffer, idF32});
      Emit(out, OpConstant, {idU64, idAddr, uint32_t(paramAddress & 0xFFFFFFFFu), uint32_t(paramAddress >> 32)});
      Emit(out, OpConstant, {idU32, idC0, 0});
      Emit(out, OpConstant, {idU32, idC6, 6});
      Emit(out, OpConstant, {idF32, idHalf, 0x3F000000u});
      Emit(out, OpConstant, {idF32, idZero, 0u});
    }
    if (op == OpMemoryModel && w[1] == AddrLogical) {
      Emit(out, OpMemoryModel, {AddrPhysicalStorageBuffer64, w[2]});
      continue;
    }
    if (ii == defAt[skyF]) {  // F itself, under its new id
      size_t o = out.size();
      out.insert(out.end(), w, w + wc);
      out[o + 2] = f0;
    } else if (op == OpDecorate && wc >= 3 && w[1] == skyF) {
      continue;  // (decorations such as NoContraction belonged to the conversion)
    } else {
      out.insert(out.end(), w, w + wc);
    }
    if (ii == at) {
      uint32_t ptr = fresh(), pk = fresh(), k = fresh(), ps = fresh(), sf = fresh(), on = fresh(), kk = fresh(),
               h = fresh(), sh = fresh();
      Emit(out, OpConvertUToPtr, {idPtrStruct, ptr, idAddr});
      Emit(out, OpAccessChain, {idPtrFloat, pk, ptr, idC0});
      Emit(out, OpLoad, {idF32, k, pk, MemAligned, 4});
      Emit(out, OpAccessChain, {idPtrFloat, ps, ptr, idC6});
      Emit(out, OpLoad, {idF32, sf, ps, MemAligned, 4});
      Emit(out, OpFOrdGreaterThan, {idBool, on, sf, idHalf});
      Emit(out, OpSelect, {idF32, kk, on, k, idZero});
      Emit(out, OpFMul, {idF32, h, kk, idHalf});
      Emit(out, OpFMul, {idF32, sh, h, skyS});        // k * width / 2: the shift of infinity, in pixels
      Emit(out, OpFSub, {idF32, skyF, f0, sh});
    }
  }
  out[3] = bound;
  if (log) *log = "sky drawn in compute (cube map read by the pixel's direction)";
  return PatchResult::Patched;
}

}  // namespace stereo3d
