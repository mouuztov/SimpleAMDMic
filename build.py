#!/usr/bin/env python3
import os, re, shutil, subprocess, plistlib, json
from pathlib import Path

DEV = Path(os.environ.get("KEXT_DEV_DIR", Path(__file__).resolve().parent.parent))
ROOT = Path(__file__).resolve().parent
XNU = DEV / "xnu-kxld/libkern"
SDK = DEV / "MacKernelSDK"
LILU = DEV / "Lilu/Lilu"
AMDMIC = ROOT / "AMDMicrophone.kext"

GEN = ROOT / "Generated"
KXLD_DST = GEN / "kxld"
HDR_DST = GEN / "Headers"
OBJ = ROOT / "Build/obj"
KEXT = ROOT / "Build/SimpleAMDMic.kext"

for d in (KXLD_DST, HDR_DST / "libkern", HDR_DST / "mach-o/x86_64", GEN / "Payload", OBJ, KEXT / "Contents/MacOS"):
    d.mkdir(parents=True, exist_ok=True)

# 1. Prepare patched xnu kxld sources (using smic_* hooks)
for p in (XNU / "kxld").glob("*"):
    if p.suffix not in (".c", ".h") or p.name.startswith("WKdm"):
        continue
    text = p.read_text()
    text = text.replace("#include <libkern/kernel_mach_header.h>", "#include <mach-o/loader.h>\n#include <mach/kmod.h>")
    text = text.replace('#include "../../osfmk/mach/machine.h"', "#include <mach/machine.h>")
    if p.name == "kxld_copyright.c":
        text = text.replace("strnstr(str,", "strnstr((char *)(uintptr_t)str,")
    if p.name == "kxld_sym.c":
        text = text.replace("strnstr(name,", "strnstr((char *)(uintptr_t)name,")
    if p.name == "kxld_seg.c":
        text = re.sub(r"(kxld_addr_t\s+my_link_addr)\s*;", r"\1 = 0;", text)
    if p.name == "kxld_reloc.c":
        for typ in ("32", "64"):
            text = text.replace(f"uint{typ}_t instr{typ} = *instr{typ}p;",
                                f"uint{typ}_t instr{typ}; memcpy(&instr{typ}, instruction, sizeof(instr{typ}));")
            text = text.replace(f"instr{typ} = *instr{typ}p;", f"memcpy(&instr{typ}, instruction, sizeof(instr{typ}));")
            text = text.replace(f"*instr{typ}p = instr{typ};", f"memcpy(instruction, &instr{typ}, sizeof(instr{typ}));")
        text = text.replace('#include "kxld_reloc.h"', '#include "kxld_reloc.h"\nextern uint64_t smic_branch_stub(uint64_t);')
        branch = "\t\t\trval = calculate_displacement_x86_64(target, adjustment, &instr32);"
        assert text.count(branch) == 1, "Branch relocation pattern not found"
        text = text.replace(branch, """\t\t\tif (type == X86_64_RELOC_BRANCH &&
\t\t\t    ABSOLUTE_VALUE((int64_t)(target + instr32 - adjustment)) >= X86_64_RIP_RELATIVE_LIMIT) {
\t\t\t\ttarget = smic_branch_stub(target + instr32);
\t\t\t\trequire_action(target, finish, rval = KERN_FAILURE);
\t\t\t\tinstr32 = 0;
\t\t\t}
""" + branch)
    if p.name == "kxld_kext.c":
        text = text.replace("#include <libkern/OSKextLibPrivate.h>", "extern void smic_weak_reference(void);")
        text = text.replace("&kext_weak_symbol_referenced", "&smic_weak_reference")
    if p.name == "kxld_util.c":
        text = text.replace("#include <kern/kalloc.h>", '#include "SMicAlloc.h"')
        text = text.replace("#include <vm/vm_kern.h>", "")
        text = text.replace("kheap_alloc_tag(KHEAP_DATA_PRIVATE, size, Z_WAITOK | Z_ZERO,\n\t    VM_KERN_MEMORY_OSKEXT)", "smic_alloc(size)")
        text = text.replace("kheap_free(KHEAP_DEFAULT, ptr, size)", "smic_free(ptr, size)")
        text = text.replace("kheap_free(KHEAP_DEFAULT, ptr, round_page(size))", "smic_free(ptr, round_page(size))")
    (KXLD_DST / p.name).write_text(text)

for name in ("kxld.h", "kxld_types.h", "prelink.h"):
    shutil.copyfile(XNU / "libkern" / name, KXLD_DST / name)
    shutil.copyfile(XNU / "libkern" / name, HDR_DST / "libkern" / name)

sys_sdk = Path(subprocess.check_output(["xcrun", "--show-sdk-path"], text=True).strip())
for name in ("stab.h", "x86_64/reloc.h"):
    shutil.copyfile(sys_sdk / "usr/include/mach-o" / name, HDR_DST / "mach-o" / name)

# 2. Embed AMDMicrophone.kext payload
info = plistlib.loads((AMDMIC / "Contents/Info.plist").read_bytes())
raw = (AMDMIC / "Contents/MacOS" / info["CFBundleExecutable"]).read_bytes()
assert raw[:4] == b"\xcf\xfa\xed\xfe", "Expected 64-bit Mach-O"
info["_PrelinkBundlePath"] = "/EFI/OC/Kexts/SimpleAMDMic.kext/Contents/Resources/Payload/AMDMicrophone.kext"
info["_PrelinkExecutableRelativePath"] = "Contents/MacOS/" + info["CFBundleExecutable"]
plist_bytes = plistlib.dumps(info, fmt=plistlib.FMT_XML) + b"\0"

(GEN / "Payload/amdmicrophone_plist.bin").write_bytes(plist_bytes)
(GEN / "Payload/amdmicrophone_exec.bin").write_bytes(raw)

(GEN / "Payload.S").write_text(f""".section __DATA_CONST,__const
.p2align 3
.globl _smic_blob_plist
_smic_blob_plist:
.incbin "{(GEN / 'Payload/amdmicrophone_plist.bin').as_posix()}"
.p2align 3
.globl _smic_blob_exec
_smic_blob_exec:
.incbin "{(GEN / 'Payload/amdmicrophone_exec.bin').as_posix()}"
""")

libs = list(info.get("OSBundleLibraries", {}).keys())
(GEN / "Payload.cpp").write_text(f"""#include "SMicPayload.hpp"
extern "C" const unsigned char smic_blob_plist[];
extern "C" const unsigned char smic_blob_exec[];
namespace smic {{
const char moduleIdentifier[] = {json.dumps(info["CFBundleIdentifier"])};
const char * const modulePlist = reinterpret_cast<const char *>(smic_blob_plist);
const uint8_t * const moduleExecutable = smic_blob_exec;
const size_t moduleExecutableSize = {len(raw)};
const char * const moduleLibraries[] = {{ {", ".join(json.dumps(k) for k in libs)} }};
const size_t moduleLibraryCount = {len(libs)};
}}
""")

# 3. Compile all sources
common_flags = [
    "-arch", "x86_64",
    "-mmacosx-version-min=10.15",
    "-mkernel",
    "-Os",
    "-fvisibility=hidden",
    "-fno-builtin",
    "-fno-stack-protector",
    "-fno-asynchronous-unwind-tables",
    "-mno-red-zone", "-mno-sse", "-mno-sse2", "-mno-mmx",
    "-nostdinc",
    "-Wno-deprecated-declarations", "-Wno-sign-conversion", "-Wno-shadow",
    "-DKERNEL=1", "-DKERNEL_PRIVATE=1",
    "-D__ASSERT_MACROS_DEFINE_VERSIONS_WITHOUT_UNDERSCORES=1",
    "-DPRODUCT_NAME=SimpleAMDMic",
    "-DMODULE_VERSION=1.0.0",
    "-DLILU_CUSTOM_KMOD_INIT=1",
    "-I", str(HDR_DST),
    "-I", str(KXLD_DST),
    "-I", str(ROOT / "Sources"),
    "-I", str(LILU),
    "-I", str(SDK / "Headers"),
]

c_sources = [ROOT / "Sources/kmod_info.c"] + sorted(KXLD_DST.glob("*.c"))
cpp_sources = [
    ROOT / "Sources/SMicAlloc.cpp",
    ROOT / "Sources/SMicMachO.cpp",
    ROOT / "Sources/SMicStart.cpp",
    ROOT / "Sources/kern_start.cpp",
    LILU / "Library/plugin_start.cpp",
    GEN / "Payload.cpp",
]
asm_sources = [GEN / "Payload.S"]

objs = []
for src in c_sources:
    out = OBJ / (src.stem + ".o")
    cmd = ["clang", "-std=gnu11", *common_flags, "-c", str(src), "-o", str(out)]
    subprocess.run(cmd, check=True)
    objs.append(str(out))

for src in cpp_sources:
    out = OBJ / (src.stem + ".o")
    cmd = ["clang++", "-std=c++17", "-fno-exceptions", "-fno-rtti", *common_flags, "-c", str(src), "-o", str(out)]
    subprocess.run(cmd, check=True)
    objs.append(str(out))

for src in asm_sources:
    out = OBJ / (src.stem + "_asm.o")
    cmd = ["clang", "-arch", "x86_64", "-mmacosx-version-min=10.15", "-c", str(src), "-o", str(out)]
    subprocess.run(cmd, check=True)
    objs.append(str(out))

# 4. Link into Mach-O MH_KEXT_BUNDLE
bin_out = KEXT / "Contents/MacOS/SimpleAMDMic"
link_cmd = [
    "clang++", "-arch", "x86_64", "-mmacosx-version-min=10.15",
    "-Xlinker", "-kext",
    "-nostdlib",
    "-L", str(SDK / "Library/universal"),
    "-Wl,-no_fixup_chains",
    "-Wl,-undefined,dynamic_lookup",
    *objs,
    "-lkmodc++", "-lkmod",
    "-o", str(bin_out),
]
subprocess.run(link_cmd, check=True)
shutil.copyfile(ROOT / "Info.plist", KEXT / "Contents/Info.plist")
print("SUCCESS: Built", bin_out, f"({bin_out.stat().st_size} bytes)")
