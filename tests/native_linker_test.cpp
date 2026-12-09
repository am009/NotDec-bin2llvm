#include "notdec-bin2llvm/link/NativeAddressResolver.h"
#include "notdec-bin2llvm/link/NativeLinkedImage.h"

#include <LIEF/ELF/Binary.hpp>
#include <LIEF/ELF/Parser.hpp>

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>

namespace {

using namespace notdec::bin2llvm;

bool expectTrue(bool condition, const char *label) {
  if (condition) {
    return true;
  }
  std::cerr << label << '\n';
  return false;
}

bool testResolverPieRules() {
  NativeAddressResolver resolver;
  resolver.setBinaryKind(NativeBinaryKind::PieOrShared);
  resolver.setPointerByteSize(8);
  resolver.addInternalFunction(0x2000, "FUN_2000");
  resolver.addInternalFunction(0x401000, "app_fn");
  resolver.addInternalFunction(0x402000, "runtime_fn", true);
  resolver.addExternalPltStub(0x405000, "ext_fn");
  resolver.addPcThunk(0x404000, "ecx");

  bool ok = true;

  // PIE + RawImmediate must never symbolize, even on an exact
  // internal-function hit (the mov $0x2000 / BUFSIZ case).
  ResolvedConstant raw = resolver.resolveConstant(
      0x2000, 8, ConstantAddressOrigin::RawImmediate);
  ok &= expectTrue(raw.RefKind == ResolvedConstant::Kind::ScalarInteger,
                   "PIE RawImmediate 0x2000 was symbolized");

  ResolvedConstant lea = resolver.resolveConstant(
      0x401000, 8, ConstantAddressOrigin::PcRelativeLea);
  ok &= expectTrue(lea.RefKind == ResolvedConstant::Kind::FunctionRef &&
                       !lea.IsExternal && lea.Name == "app_fn" &&
                       lea.Offset == 0,
                   "PIE PcRelativeLea internal function not resolved");

  ResolvedConstant glue = resolver.resolveConstant(
      0x402000, 8, ConstantAddressOrigin::PcRelativeLea);
  ok &= expectTrue(glue.RefKind == ResolvedConstant::Kind::ScalarInteger,
                   "PIE PcRelativeLea runtime glue was symbolized");

  ResolvedConstant plt = resolver.resolveConstant(
      0x405000, 8, ConstantAddressOrigin::PcRelativeLea);
  ok &= expectTrue(plt.RefKind == ResolvedConstant::Kind::FunctionRef &&
                       plt.IsExternal && plt.Name == "ext_fn",
                   "PIE PcRelativeLea PLT stub not resolved as external");

  ResolvedConstant thunk = resolver.resolveConstant(
      0x404000, 8, ConstantAddressOrigin::PcRelativeLea);
  ok &= expectTrue(thunk.RefKind == ResolvedConstant::Kind::ScalarInteger,
                   "PIE PcRelativeLea PC thunk was symbolized");

  ResolvedCallTarget thunkCall = resolver.resolveDirectCall(0x404000);
  ok &= expectTrue(thunkCall.TargetKind ==
                       ResolvedCallTarget::Kind::PcThunk &&
                   thunkCall.Name == "ecx",
                   "direct call to PC thunk not resolved");

  ResolvedCallTarget pltCall = resolver.resolveDirectCall(0x405000);
  ok &= expectTrue(pltCall.TargetKind ==
                       ResolvedCallTarget::Kind::ExternalFunction &&
                   pltCall.Name == "ext_fn",
                   "direct call to PLT stub not resolved");

  ResolvedCallTarget internalCall = resolver.resolveDirectCall(0x401000);
  ok &= expectTrue(internalCall.TargetKind ==
                       ResolvedCallTarget::Kind::InternalFunction &&
                   internalCall.Name == "app_fn",
                   "direct call to internal function not resolved");

  ResolvedCallTarget tailPlt = resolver.resolveTailBranch(0x405000);
  ok &= expectTrue(tailPlt.TargetKind ==
                       ResolvedCallTarget::Kind::ExternalFunction,
                   "tail branch to PLT stub not resolved");

  return ok;
}

bool testResolverExecRules() {
  NativeAddressResolver resolver;
  // Default binary kind is Executable for synthetic tests.
  resolver.addInternalFunction(0x401000, "app_fn");
  resolver.addInternalFunction(0x402000, "runtime_fn", true);
  resolver.addExternalPltStub(0x405000, "ext_fn");

  bool ok = true;
  ok &= expectTrue(resolver.binaryKind() == NativeBinaryKind::Executable,
                   "default binary kind is not Executable");

  ResolvedConstant raw = resolver.resolveConstant(
      0x401000, 8, ConstantAddressOrigin::RawImmediate);
  ok &= expectTrue(raw.RefKind == ResolvedConstant::Kind::FunctionRef &&
                       !raw.IsExternal && raw.Name == "app_fn",
                   "ET_EXEC RawImmediate internal function not resolved");

  ResolvedConstant glue = resolver.resolveConstant(
      0x402000, 8, ConstantAddressOrigin::RawImmediate);
  ok &= expectTrue(glue.RefKind == ResolvedConstant::Kind::ScalarInteger,
                   "ET_EXEC RawImmediate runtime glue was symbolized");

  ResolvedConstant plt = resolver.resolveConstant(
      0x405000, 8, ConstantAddressOrigin::RawImmediate);
  ok &= expectTrue(plt.RefKind == ResolvedConstant::Kind::FunctionRef &&
                       plt.IsExternal && plt.Name == "ext_fn",
                   "ET_EXEC RawImmediate PLT stub not resolved as external");

  return ok;
}

bool testResolverIndirectAndStaticMemory() {
  NativeAddressResolver emptyResolver;
  bool ok = true;
  ok &= expectTrue(emptyResolver.empty(), "fresh resolver is not empty");

  NativeAddressResolver resolver;
  resolver.addIndirectExternalFunctionSlot(0x500000, "ext_fn");
  resolver.addRelocatedInternalFunctionSlot(0x501000, "app_fn", true);
  resolver.addRelocatedInternalFunctionSlot(0x502000, "app_fn", false);
  resolver.addCopyExternalDataSlot(0x503000, "stdout");
  resolver.addGotExternalDataSlot(0x504000, "ext_data");

  ok &= expectTrue(!resolver.empty(), "populated resolver reports empty");

  ResolvedIndirectSlot external = resolver.resolveIndirectSlot(0x500000);
  ok &= expectTrue(external.SlotKind ==
                           ResolvedIndirectSlot::Kind::ExternalFunction &&
                       external.Name == "ext_fn",
                   "indirect external slot not resolved");

  ResolvedIndirectSlot relro = resolver.resolveIndirectSlot(0x501000);
  ok &= expectTrue(relro.SlotKind ==
                       ResolvedIndirectSlot::Kind::RelroInternalFunction &&
                   relro.Name == "app_fn",
                   "indirect RELRO internal slot not resolved");

  ResolvedIndirectSlot mutableSlot = resolver.resolveIndirectSlot(0x502000);
  ok &= expectTrue(mutableSlot.SlotKind ==
                       ResolvedIndirectSlot::Kind::MutableRelocatedSlot &&
                   mutableSlot.Name == "app_fn",
                   "indirect mutable relocated slot not resolved");

  ResolvedMemorySlot copyRead =
      resolver.resolveStaticMemory(0x503000, 8, false);
  ok &= expectTrue(copyRead.SlotKind ==
                       ResolvedMemorySlot::Kind::CopyExternalData &&
                   copyRead.Name == "stdout",
                   "static copy slot read not resolved");

  ResolvedMemorySlot copyWrite =
      resolver.resolveStaticMemory(0x503000, 8, true);
  ok &= expectTrue(copyWrite.SlotKind ==
                       ResolvedMemorySlot::Kind::CopyExternalData,
                   "static copy slot write not resolved");

  ResolvedMemorySlot gotData =
      resolver.resolveStaticMemory(0x504000, 8, false);
  ok &= expectTrue(gotData.SlotKind ==
                       ResolvedMemorySlot::Kind::GotExternalData &&
                   gotData.Name == "ext_data",
                   "static GOT external data read not resolved");

  ResolvedMemorySlot gotFn =
      resolver.resolveStaticMemory(0x500000, 8, false);
  ok &= expectTrue(gotFn.SlotKind ==
                       ResolvedMemorySlot::Kind::GotExternalFunction &&
                   gotFn.Name == "ext_fn",
                   "static GOT external function not resolved");

  ResolvedMemorySlot relroSlot =
      resolver.resolveStaticMemory(0x501000, 8, false);
  ok &= expectTrue(relroSlot.SlotKind ==
                       ResolvedMemorySlot::Kind::RelroPointerSlot &&
                   relroSlot.IsRelroImmutable,
                   "static RELRO pointer slot not resolved");

  ResolvedConstant copyConst = resolver.resolveConstant(
      0x503000, 8, ConstantAddressOrigin::PcRelativeLea);
  ok &= expectTrue(copyConst.RefKind ==
                           ResolvedConstant::Kind::GlobalDataRef &&
                       copyConst.IsExternal &&
                   copyConst.Name == "stdout",
                   "copy slot constant not resolved as global data");

  return ok;
}

std::string fixturePath(const char *argv0, const std::string &relative) {
  std::error_code ec;
  std::filesystem::path direct(relative);
  if (std::filesystem::exists(direct, ec)) {
    return direct.string();
  }
  std::filesystem::path parentRelative =
      std::filesystem::path("..") / relative;
  if (std::filesystem::exists(parentRelative, ec)) {
    return parentRelative.string();
  }
  if (argv0 != nullptr) {
    std::filesystem::path exePath(argv0);
    // argv0 like ./build/bin/native_linker_test -> repo root is ../..
    std::filesystem::path fromExe =
        exePath.parent_path().parent_path() / relative;
    if (std::filesystem::exists(fromExe, ec)) {
      return fromExe.string();
    }
  }
  return relative;
}

bool fixtureExists(const std::string &path) {
  std::error_code ec;
  return std::filesystem::exists(std::filesystem::path(path), ec);
}

std::unique_ptr<LIEF::ELF::Binary> parseFixture(const std::string &path) {
  try {
    return LIEF::ELF::Parser::parse(path);
  } catch (const std::exception &error) {
    std::cerr << "failed to parse fixture " << path << ": " << error.what()
              << '\n';
    return nullptr;
  }
}

bool testLinkedImageX86_64(const char *argv0) {
  std::string path = fixturePath(
      argv0, "tests/fixtures/native/downloads/fortune-x86_64/usr/games/fortune");
  if (!fixtureExists(path)) {
    std::cerr << "skipping x86_64 fortune fixture (not found)\n";
    return true;
  }
  auto binary = parseFixture(path);
  if (!binary) {
    return false;
  }
  NativeLinkedImage image = NativeLinkedImage::build(*binary);

  bool ok = true;
  ok &= expectTrue(image.binaryKind() == NativeBinaryKind::PieOrShared,
                   "x86_64 fortune is not PieOrShared");
  ok &= expectTrue(!image.relroRanges().empty(),
                   "x86_64 fortune has no RELRO ranges");
  ok &= expectTrue(!image.pltEntries().empty(),
                   "x86_64 fortune has no PLT entries");
  ok &= expectTrue(!image.relocations().empty(),
                   "x86_64 fortune has no relocations");

  bool hasInterestingRelocation = false;
  for (const NativeRelocatedSlot &slot : image.relocations()) {
    if (slot.Kind == NativeRelocationKind::Copy ||
        slot.Kind == NativeRelocationKind::JumpSlot ||
        slot.Kind == NativeRelocationKind::Relative) {
      hasInterestingRelocation = true;
      break;
    }
  }
  ok &= expectTrue(hasInterestingRelocation,
                   "x86_64 fortune has no Copy/JumpSlot/Relative relocation");

  // .init lives at 0x2000 in this fixture and is runtime glue.
  ok &= expectTrue(image.isRuntimeGlueAddress(0x2000),
                   "x86_64 fortune 0x2000 (.init) is not runtime glue");

  ok &= expectTrue(image.findSection(".init") != nullptr,
                   "x86_64 fortune .init section not found");
  ok &= expectTrue(image.plt0GotSlot().has_value(),
                   "x86_64 fortune plt0 GOT slot not recorded");
  ok &= expectTrue(image.startupHooks().EntryPoint != 0,
                   "x86_64 fortune entry point not recorded");
  ok &= expectTrue(!image.hasTextRelocations(),
                   "x86_64 fortune unexpectedly has text relocations");
  ok &= expectTrue(!image.relocatedPointers().empty(),
                   "x86_64 fortune has no relocated pointers");
  ok &= expectTrue(!image.relroRanges().empty() &&
                       image.isRelroAddress(image.relroRanges().front().Start),
                   "x86_64 fortune RELRO range does not contain its start");
  const NativeLinkedEntity *fgets = image.entityByName("fgets");
  ok &= expectTrue(fgets != nullptr &&
                       fgets->Kind == NativeEntityKind::ExternalFunction,
                   "x86_64 fortune fgets entity not an external function");
  return ok;
}

bool testLinkedImageI386(const char *argv0) {
  std::string path = fixturePath(
      argv0, "tests/fixtures/native/downloads/fortune-i386/usr/games/fortune");
  if (!fixtureExists(path)) {
    std::cerr << "skipping i386 fortune fixture (not found)\n";
    return true;
  }
  auto binary = parseFixture(path);
  if (!binary) {
    return false;
  }
  NativeLinkedImage image = NativeLinkedImage::build(*binary);

  bool ok = true;
  ok &= expectTrue(image.binaryKind() == NativeBinaryKind::PieOrShared,
                   "i386 fortune is not PieOrShared");
  ok &= expectTrue(image.pointerSize() == 4,
                   "i386 fortune pointer size is not 4");
  ok &= expectTrue(!image.pltEntries().empty(),
                   "i386 fortune has no PLT entries");
  ok &= expectTrue(!image.relocations().empty(),
                   "i386 fortune has no relocations");
  ok &= expectTrue(!image.relocatedPointers().empty(),
                   "i386 fortune RELATIVE implicit addends not applied");
  if (!image.pltEntries().empty()) {
    ok &= expectTrue(image.pltEntryAtStub(image.pltEntries().front().StubAddress) !=
                         nullptr,
                     "i386 fortune PLT stub round-trip lookup failed");
    ok &= expectTrue(image.pltEntryAtGot(image.pltEntries().front().GotAddress) !=
                         nullptr,
                     "i386 fortune PLT GOT round-trip lookup failed");
  }
  return ok;
}

} // namespace

int main(int argc, char **argv) {
  if (argc < 1) {
    return EXIT_FAILURE;
  }
  bool ok = true;
  ok &= testResolverPieRules();
  ok &= testResolverExecRules();
  ok &= testResolverIndirectAndStaticMemory();
  ok &= testLinkedImageX86_64(argv[0]);
  ok &= testLinkedImageI386(argv[0]);
  return ok ? EXIT_SUCCESS : EXIT_FAILURE;
}
