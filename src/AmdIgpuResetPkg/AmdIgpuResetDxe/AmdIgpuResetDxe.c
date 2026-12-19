/** @file
  AmdIgpuResetDxe: reset the AMD Granite Ridge iGPU (PCI 1002:13C0) at VM boot,
  before the AMD GOP driver and the guest OS initialize it.

  Load it from a PCI option ROM image placed ahead of the AMD GOP driver image.

  Reset sequence, validated from the host with
  `igpu-mode2-reset.py --disallow-gfxoff --psp-destroy --mode2`, copied from Linux amdgpu:
    1. SMU GetSmuVersion                    mailbox sanity check
    2. SMU DisallowGfxOff                   amdgpu_device_fini_hw() ungates power gating;
                                            gfx_v10_0_set_powergating_state() sends it for GC 10.3.6
    3. PSP GFX_CTRL_CMD_ID_DESTROY_RINGS    psp_v13_0_ring_stop()
    4. SMU GfxDeviceDriverReset(MODE2)      nv_asic_mode2_reset(), smu_v13_0_5_mode2_reset()
  Since 0.2-lar1 (tested on a Ryzen 7 9800X3D, 2026-11-11) it treats only the fresh-POST
  mailbox value 0x80000000 as clean and resets on anything else (the original only
  reset on ring-create commands, and skipped a dirty 0x800B0000 left by the Windows
  driver). It fails closed: if the device is unreachable, or any step of the reset is
  not confirmed, it powers the VM off before the GOP driver or Windows can touch a
  device in an unknown state. GC registers are read only after DisallowGfxOff.
  Since 0.3 it also leaves the device alone at 0x800B0000 if all MMHUB address spaces are off:
  the Windows driver was stopped cleanly (iGPU disabled), and the SMU then does not
  acknowledge DisallowGfxOff.

  Log: QEMU debugcon on I/O port 0x402, if present
  (-debugcon file:debug.log -global isa-debugcon.iobase=0x402).

  SPDX-License-Identifier: MIT
**/

#include <Uefi.h>
#include <IndustryStandard/Acpi.h>
#include <IndustryStandard/Pci.h>
#include <Library/BaseLib.h>
#include <Library/IoLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Protocol/PciIo.h>

//
// Set to 1 to reset on every boot, even when the PSP mailbox looks clean.
//
#define ALWAYS_RESET  0

#define IGPU_ID       0x13C01002u     // DeviceId << 16 | VendorId
#define REG_BAR_CFG   0x24            // config offset of the MMIO register BAR (PCI BAR5)

//
// Granite Ridge IP-discovery segment bases (dword units), from icex/macos-raphael-igpu.
//
#define NBIO_SEG0  0x0u
#define NBIO_SEG2  0xD20u
#define MP_SEG0    0x16000u
#define GC_SEG0    0x1260u
#define GC_SEG1    0xA000u
#define MMHUB_SEG1 0x1A000u
#define BAR5_OFF(Seg, Dw)  (((Seg) + (Dw)) * 4u)

#define PCIE_INDEX2  BAR5_OFF (NBIO_SEG0, 0x0E)    // regBIF_BX0_PCIE_INDEX2       nbio_7_2_0_offset.h
#define PCIE_DATA2   BAR5_OFF (NBIO_SEG0, 0x0F)    // regBIF_BX0_PCIE_DATA2
#define MEMSIZE      BAR5_OFF (NBIO_SEG2, 0xC3)    // regRCC_DEV0_EPF0_0_RCC_CONFIG_MEMSIZE
#define PSP_C2P_64   BAR5_OFF (MP_SEG0, 0x80)      // regMP0_SMN_C2PMSG_64          mp_13_0_2_offset.h
#define GRBM_STATUS  BAR5_OFF (GC_SEG0, 0xDA4)     // mmGRBM_STATUS                 gc_10_3_0_offset.h
#define CP_STAT      BAR5_OFF (GC_SEG0, 0xF40)     // mmCP_STAT
#define RLC_CNTL     BAR5_OFF (GC_SEG1, 0x4C00)    // mmRLC_CNTL
#define MM_CONTEXT0_CNTL  BAR5_OFF (MMHUB_SEG1, 0x740)  // mmMMVM_CONTEXT0_CNTL, mmhub_2_3_0_offset.h

#define SMN_MP1(Dw)  (((Dw) + 0xB00000u / 4 + MP_SEG0) * 4u)  // smu_v13_0_5_ppt.c defines
#define SMU_MSG      SMN_MP1 (0xBEE142u)          // mmMP1_C2PMSG_2   (0x03B10508)
#define SMU_RESP     SMN_MP1 (0xBEE261u)          // mmMP1_C2PMSG_33  (0x03B10984)
#define SMU_ARG      SMN_MP1 (0xBEE262u)          // mmMP1_C2PMSG_34  (0x03B10988)

#define MSG_GET_SMU_VERSION          2u           // smu_v13_0_5_ppsmc.h
#define MSG_GFX_DEVICE_DRIVER_RESET  10u
#define MSG_DISALLOW_GFXOFF          23u
#define MODE2_RESET                  2u

#define PSP_DESTROY_RINGS  0x00030000u            // psp_gfx_if.h
#define PSP_CMD_MASK       0x000F0000u
#define PSP_RESP_MASK      0x8000FFFFu            // MBOX_TOS_RESP_MASK  amdgpu_psp.h
#define PSP_RESP_DONE      0x80000000u            // MBOX_TOS_RESP_FLAG
#define PSP_FRESH          0x80000000u            // response flag only, no command ever sent
#define PSP_DRIVER_UNLOADED  0x800B0000u          // seen after Windows disabled the iGPU

#ifdef AMD_IGPU_DIAG
//
// Diagnostic build only (DIAG=1 src/build.sh ...): address translation state, read only.
// The *_INVALIDATE_ENG*_SEM registers are left out on purpose: reading one acquires it.
// MMHUB 2.4.1 uses the mmhub_2_3_0_offset.h layout.
//
#define GCHUB(Dw)   BAR5_OFF (GC_SEG0, Dw)        // gc_10_3_0_offset.h
#define MMHUB(Dw)   BAR5_OFF (MMHUB_SEG1, Dw)     // mmhub_2_3_0_offset.h

typedef struct {
  CONST CHAR8    *Name;
  UINT32         L2Cntl;          // VM_L2_CNTL
  UINT32         FaultStatus;     // VM_L2_PROTECTION_FAULT_STATUS
  UINT32         L1TlbCntl;       // MC_VM_MX_L1_TLB_CNTL
  UINT32         FbBase;          // MC_VM_FB_LOCATION_BASE
  UINT32         AgpTop;          // MC_VM_AGP_TOP, then AGP_BOT, AGP_BASE, SYSTEM_APERTURE_LOW, _HIGH
  UINT32         Context0Cntl;    // VM_CONTEXT0_CNTL, one dword per context
  UINT32         Context0Root;    // VM_CONTEXT0_PAGE_TABLE_BASE_ADDR_LO32, then _HI32
  UINT32         RootStride;      // bytes between contexts
} HUB_REGS;

STATIC CONST HUB_REGS  mGcHub = {
  "GC", GCHUB (0x15BC), GCHUB (0x15C8), GCHUB (0x1703), GCHUB (0x16FC), GCHUB (0x16FE), GCHUB (0x15FC), GCHUB (0x1667), 2 * 4
};
STATIC CONST HUB_REGS  mMmHub = {
  "MM", MMHUB (0x0700), MMHUB (0x070C), MMHUB (0x08F3), MMHUB (0x08EC), MMHUB (0x08EE), MMHUB (0x0740), MMHUB (0x0940), 8 * 4
};

#define MM_ATC_L2_CNTL    MMHUB (0x06C0)
#define MM_ATC_L2_CNTL2   MMHUB (0x06C1)
#define MM_ATC_L2_STATUS  MMHUB (0x06CB)
#endif

#define DEBUGCON_PORT   0x402
#define DEBUGCON_MAGIC  0xE9                      // OvmfPkg DebugIoPortQemu.c

STATIC BOOLEAN              mDebugCon;
STATIC BOOLEAN              mDone;
STATIC EFI_PCI_IO_PROTOCOL  *mPciIo;
STATIC UINT8                mRegBar;    // PciIo BarIndex of the register BAR, see FindRegisterBar()
STATIC BOOLEAN              mReadErrorLogged;
STATIC EFI_EVENT            mEvent;
STATIC VOID                 *mRegistration;

STATIC
VOID
EFIAPI
Log (
  IN CONST CHAR8  *Format,
  ...
  )
{
  CHAR8    Buffer[192];
  VA_LIST  Marker;
  UINTN    Length;
  UINTN    Index;

  if (!mDebugCon) {
    return;
  }

  VA_START (Marker, Format);
  Length = AsciiVSPrint (Buffer, sizeof (Buffer), Format, Marker);
  VA_END (Marker);
  for (Index = 0; Index < Length; Index++) {
    IoWrite8 (DEBUGCON_PORT, (UINT8)Buffer[Index]);
  }
}

STATIC
UINT32
Rd (
  IN UINT32  Offset
  )
{
  UINT32      Value;
  EFI_STATUS  Status;

  Status = mPciIo->Mem.Read (mPciIo, EfiPciIoWidthUint32, mRegBar, Offset, 1, &Value);
  if (EFI_ERROR (Status)) {
    if (!mReadErrorLogged) {
      mReadErrorLogged = TRUE;
      Log ("AmdIgpuReset:   read of BAR index %u offset 0x%x failed: %r\n", mRegBar, Offset, Status);
    }

    return MAX_UINT32;
  }

  return Value;
}

STATIC
VOID
Wr (
  IN UINT32  Offset,
  IN UINT32  Value
  )
{
  mPciIo->Mem.Write (mPciIo, EfiPciIoWidthUint32, mRegBar, Offset, 1, &Value);
}

STATIC
UINT32
SmnRd (
  IN UINT32  Address
  )
{
  // amdgpu_device_indirect_rreg()
  Wr (PCIE_INDEX2, Address);
  Rd (PCIE_INDEX2);
  return Rd (PCIE_DATA2);
}

STATIC
VOID
SmnWr (
  IN UINT32  Address,
  IN UINT32  Value
  )
{
  // amdgpu_device_indirect_wreg()
  Wr (PCIE_INDEX2, Address);
  Rd (PCIE_INDEX2);
  Wr (PCIE_DATA2, Value);
  Rd (PCIE_DATA2);
}

STATIC
UINT32
SmuPoll (
  IN UINTN  TimeoutMs
  )
{
  UINT32  Response;

  for ( ; ;) {
    Response = SmnRd (SMU_RESP);
    if ((Response != 0) || (TimeoutMs == 0)) {
      return Response;
    }

    TimeoutMs--;
    gBS->Stall (1000);
  }
}

/**
  smu_msg_v1_send_msg(): pre-poll, clear response, write argument, write message, post-poll.
  amdgpu does not send when the previous response is 0 (busy) or an unknown value, except
  for the first message after init, where it skips the pre-poll.
**/
STATIC
BOOLEAN
SmuSend (
  IN  UINT32   Message,
  IN  UINT32   Argument,
  IN  UINTN    TimeoutMs,
  IN  BOOLEAN  First,
  OUT UINT32   *OutArgument OPTIONAL
  )
{
  UINT32  Pre;
  UINT32  Response;

  Pre = SmuPoll (2000);
  if (!(First && (Pre == 0)) && (Pre != 1) && ((Pre < 0xFC) || (Pre > 0xFF))) {
    Log ("AmdIgpuReset:   SMU mailbox not ready (0x%x), message %u not sent\n", Pre, Message);
    return FALSE;
  }

  SmnWr (SMU_RESP, 0);
  SmnWr (SMU_ARG, Argument);
  SmnWr (SMU_MSG, Message);
  Response = SmuPoll (TimeoutMs);
  if (OutArgument != NULL) {
    *OutArgument = SmnRd (SMU_ARG);
  }

  Log ("AmdIgpuReset:   SMU message %u arg %u: before 0x%x, response 0x%x\n", Message, Argument, Pre, Response);
  return Response == 1;
}

/**
  Log the mailbox state. GC registers are read only when WithGc is set, which callers
  do only after DisallowGfxOff, and nothing is read at all without debugcon.
**/
STATIC
VOID
LogState (
  IN CONST CHAR8  *When,
  IN BOOLEAN      WithGc
  )
{
  if (!mDebugCon) {
    return;
  }

  if (!WithGc) {
    Log ("AmdIgpuReset: %a: PSP 0x%08x MEMSIZE 0x%08x\n", When, Rd (PSP_C2P_64), Rd (MEMSIZE));
    return;
  }

  Log (
    "AmdIgpuReset: %a: PSP 0x%08x MEMSIZE 0x%08x GRBM_STATUS 0x%08x CP_STAT 0x%08x RLC_CNTL 0x%08x\n",
    When,
    Rd (PSP_C2P_64),
    Rd (MEMSIZE),
    Rd (GRBM_STATUS),
    Rd (CP_STAT),
    Rd (RLC_CNTL)
    );
}

#ifdef AMD_IGPU_DIAG

/**
  Log one hub's translation setup. Each line is written before the next group is read, so
  if a read hangs the host the log shows how far it got.
**/
STATIC
VOID
LogHub (
  IN CONST CHAR8     *When,
  IN CONST HUB_REGS  *Hub
  )
{
  UINT32  Index;
  UINT32  Cntl;
  UINT32  Root;

  Log ("AmdIgpuReset: diag %a %a: reading\n", When, Hub->Name);
  Log (
    "AmdIgpuReset: diag %a %a: L2_CNTL 0x%08x L1_TLB 0x%08x FAULT 0x%08x\n",
    When,
    Hub->Name,
    Rd (Hub->L2Cntl),
    Rd (Hub->L1TlbCntl),
    Rd (Hub->FaultStatus)
    );
  Log (
    "AmdIgpuReset: diag %a %a: FB_BASE 0x%08x AGP top/bot/base 0x%08x 0x%08x 0x%08x SYS lo/hi 0x%08x 0x%08x\n",
    When,
    Hub->Name,
    Rd (Hub->FbBase),
    Rd (Hub->AgpTop),
    Rd (Hub->AgpTop + 4),
    Rd (Hub->AgpTop + 8),
    Rd (Hub->AgpTop + 12),
    Rd (Hub->AgpTop + 16)
    );
  for (Index = 0; Index < 16; Index++) {
    Cntl = Rd (Hub->Context0Cntl + Index * 4);
    Root = Hub->Context0Root + Index * Hub->RootStride;
    Log (
      "AmdIgpuReset: diag %a %a: ctx %u CNTL 0x%08x%a root 0x%08x_%08x\n",
      When,
      Hub->Name,
      Index,
      Cntl,
      (Cntl & 1) != 0 ? " ENABLED" : "",
      Rd (Root + 4),
      Rd (Root)
      );
  }
}

/**
  GC registers are read only when WithGc is set, which callers do only after DisallowGfxOff.
**/
STATIC
VOID
LogHubs (
  IN CONST CHAR8  *When,
  IN BOOLEAN      WithMm,
  IN BOOLEAN      WithGc
  )
{
  if (!mDebugCon) {
    return;
  }

  if (WithMm) {
    LogHub (When, &mMmHub);
    Log ("AmdIgpuReset: diag %a MM: reading ATC L2\n", When);
    Log (
      "AmdIgpuReset: diag %a MM: ATC_L2_CNTL 0x%08x CNTL2 0x%08x STATUS 0x%08x\n",
      When,
      Rd (MM_ATC_L2_CNTL),
      Rd (MM_ATC_L2_CNTL2),
      Rd (MM_ATC_L2_STATUS)
      );
  }

  if (WithGc) {
    LogHub (When, &mGcHub);
  }

  Log ("AmdIgpuReset: diag %a: finished\n", When);
}

#else
#define LogHubs(When, WithMm, WithGc)
#endif

/**
  Whether every MMHUB address space is disabled, as the Windows driver leaves them when it is
  stopped cleanly. MODE2 does not reset MMHUB, so this tells a clean stop from a leftover session.
**/
STATIC
BOOLEAN
MmhubIsOff (
  VOID
  )
{
  UINT32  Index;

  for (Index = 0; Index < 16; Index++) {
    if ((Rd (MM_CONTEXT0_CNTL + Index * 4) & 1) != 0) {   // all-ones also counts as on
      return FALSE;
    }
  }

  return TRUE;
}

/**
  Power the VM off before anything else initialises the iGPU. Under libvirt with
  on_poweroff=destroy this ends the domain; the reason is in the debugcon log.
**/
STATIC
VOID
FailClosed (
  IN CONST CHAR8  *Why,
  IN UINT64       Attributes
  )
{
  Log ("AmdIgpuReset: FAIL CLOSED: %a; powering the VM off\n", Why);
  mPciIo->Attributes (mPciIo, EfiPciIoAttributeOperationSet, Attributes, NULL);
  gRT->ResetSystem (EfiResetShutdown, EFI_ABORTED, 0, NULL);
  CpuDeadLoop ();
}

STATIC
BOOLEAN
PspDestroyRings (
  VOID
  )
{
  UINT32  Value;
  UINTN   Ms;

  Value = 0;
  // psp_v13_0_ring_stop(): write the command, wait 20 ms, poll for the response flag
  Wr (PSP_C2P_64, PSP_DESTROY_RINGS);
  gBS->Stall (20 * 1000);
  for (Ms = 0; Ms < 2000; Ms++) {
    Value = Rd (PSP_C2P_64);
    if ((Value & PSP_RESP_MASK) == PSP_RESP_DONE) {
      Log ("AmdIgpuReset:   PSP destroy rings: done (0x%x)\n", Value);
      return TRUE;
    }

    gBS->Stall (1000);
  }

  Log ("AmdIgpuReset:   PSP destroy rings: no response (0x%x)\n", Value);
  return FALSE;
}

STATIC
BOOLEAN
Mode2Reset (
  VOID
  )
{
  UINT32   Saved[64];
  UINT32   Now[64];
  UINT16   Command;
  UINT16   NoMaster;
  UINTN    Index;
  UINTN    Ms;
  BOOLEAN  Ok;

  // nv_asic_mode2_reset(): clear bus master, cache config space, reset,
  // restore config space, wait until NBIO reports a memory size again
  mPciIo->Pci.Read (mPciIo, EfiPciIoWidthUint16, PCI_COMMAND_OFFSET, 1, &Command);
  NoMaster = Command & (UINT16) ~EFI_PCI_COMMAND_BUS_MASTER;
  mPciIo->Pci.Write (mPciIo, EfiPciIoWidthUint16, PCI_COMMAND_OFFSET, 1, &NoMaster);
  mPciIo->Pci.Read (mPciIo, EfiPciIoWidthUint32, 0, 64, Saved);

  Ok = SmuSend (MSG_GFX_DEVICE_DRIVER_RESET, MODE2_RESET, 20000, FALSE, NULL);

  mPciIo->Pci.Read (mPciIo, EfiPciIoWidthUint32, 0, 64, Now);
  for (Index = 0; Index < 64; Index++) {
    if ((Index != PCI_COMMAND_OFFSET / 4) && (Saved[Index] != Now[Index])) {
      Log ("AmdIgpuReset:   config 0x%02x changed 0x%08x -> 0x%08x, restoring\n", (UINT32)(Index * 4), Saved[Index], Now[Index]);
      mPciIo->Pci.Write (mPciIo, EfiPciIoWidthUint32, (UINT32)(Index * 4), 1, &Saved[Index]);
    }
  }

  mPciIo->Pci.Write (mPciIo, EfiPciIoWidthUint16, PCI_COMMAND_OFFSET, 1, &Command);
  for (Ms = 0; (Rd (MEMSIZE) == MAX_UINT32) && (Ms < 2000); Ms++) {
    gBS->Stall (1000);
  }

  return Ok;
}

/**
  PciBusDxe numbers BARs logically: a 64-bit BAR uses two config registers but one BarIndex
  (PciEnumeratorSupport.c, PciParseBar()). BAR0 and BAR2 of this iGPU are 64-bit, so the
  register BAR at config offset 0x24 is not BarIndex 5. Find it by matching its address.
**/
STATIC
BOOLEAN
FindRegisterBar (
  VOID
  )
{
  UINT32                             Bar;
  UINT8                              Index;
  EFI_ACPI_ADDRESS_SPACE_DESCRIPTOR  *Desc;
  BOOLEAN                            Match;

  mPciIo->Pci.Read (mPciIo, EfiPciIoWidthUint32, REG_BAR_CFG, 1, &Bar);
  if ((Bar & 0x7) != 0) {
    Log ("AmdIgpuReset: config 0x24 = 0x%08x is not a 32-bit memory BAR\n", Bar);
    return FALSE;
  }

  for (Index = 0; Index < PCI_MAX_BAR; Index++) {
    if (EFI_ERROR (mPciIo->GetBarAttributes (mPciIo, Index, NULL, (VOID **)&Desc))) {
      continue;
    }

    Match = (Desc->ResType == ACPI_ADDRESS_SPACE_TYPE_MEM) &&
            (Desc->AddrSpaceGranularity == 32) &&
            (Desc->AddrRangeMin == (Bar & ~0xFu)) &&
            (Desc->AddrLen > PSP_C2P_64 + 4);
    Log (
      "AmdIgpuReset:   PciIo BAR %u: type %u, %lu-bit, base 0x%lx, length 0x%lx%a\n",
      Index,
      Desc->ResType,
      Desc->AddrSpaceGranularity,
      Desc->AddrRangeMin,
      Desc->AddrLen,
      Match ? "  <- registers" : ""
      );
    gBS->FreePool (Desc);
    if (Match) {
      mRegBar = Index;
      return TRUE;
    }
  }

  Log ("AmdIgpuReset: no PciIo BAR matches config 0x24 = 0x%08x\n", Bar);
  return FALSE;
}

STATIC
VOID
ResetIgpu (
  VOID
  )
{
  UINT64  Attributes;
  UINT32  Psp;
  UINT32  MemSize;
  UINT32  CpStat;
  UINT32  RlcCntl;
  UINT32  Version;
  UINTN   Ms;

  if (EFI_ERROR (mPciIo->Attributes (mPciIo, EfiPciIoAttributeOperationGet, 0, &Attributes))) {
    Attributes = 0;
  }

  mPciIo->Attributes (mPciIo, EfiPciIoAttributeOperationEnable, EFI_PCI_IO_ATTRIBUTE_MEMORY, NULL);

  if (!FindRegisterBar ()) {
    FailClosed ("register BAR not found", Attributes);
  }

  Psp     = Rd (PSP_C2P_64);
  MemSize = Rd (MEMSIZE);
  LogState ("before", FALSE);

  //
  // 0 and all-ones both mean the register BAR did not answer (a closed bridge reads 0).
  // The device state is then unknown, so it must not reach the GOP driver or Windows.
  //
  if ((MemSize == 0) || (MemSize == MAX_UINT32) || (Psp == 0) || (Psp == MAX_UINT32)) {
    FailClosed ("register BAR not answering (PSP or MEMSIZE reads 0 or all-ones)", Attributes);
  }

  LogHubs ("before", TRUE, FALSE);

  if (!ALWAYS_RESET && (Psp == PSP_FRESH)) {
    Log ("AmdIgpuReset: PSP mailbox untouched since POST, no reset needed\n");
    goto Done;
  }

  if (!ALWAYS_RESET && (Psp == PSP_DRIVER_UNLOADED) && MmhubIsOff ()) {
    Log ("AmdIgpuReset: driver was stopped cleanly (PSP 0x%08x, MMHUB off), no reset needed\n", Psp);
    goto Done;
  }

  Log ("AmdIgpuReset: PSP mailbox 0x%08x, not fresh from POST; resetting\n", Psp);

  if (!SmuSend (MSG_GET_SMU_VERSION, 0, 2000, TRUE, &Version)) {
    FailClosed ("SMU mailbox not ready or GetSmuVersion failed", Attributes);
  }

  Log ("AmdIgpuReset:   SMU firmware %u.%u.%u\n", (Version >> 16) & 0xFF, (Version >> 8) & 0xFF, Version & 0xFF);

  if (!SmuSend (MSG_DISALLOW_GFXOFF, 0, 2000, FALSE, NULL)) {
    FailClosed ("DisallowGfxOff not acknowledged", Attributes);
  }

  for (Ms = 0; (Rd (GRBM_STATUS) == MAX_UINT32) && (Ms < 1000); Ms++) {
    gBS->Stall (1000);
  }

  LogHubs ("before", FALSE, TRUE);

  if (!PspDestroyRings ()) {
    FailClosed ("PSP did not answer DESTROY_RINGS, MODE2 not sent", Attributes);
  }

  if (!Mode2Reset ()) {
    FailClosed ("MODE2 reset not acknowledged", Attributes);
  }

  Log ("AmdIgpuReset: MODE2 reset acknowledged\n");

  //
  // Verify: NBIO answers with a memory size again and the command processor and RLC
  // are idle, as observed after a good reset on 2026-11-11 (CP_STAT 0, RLC_CNTL 0).
  //
  MemSize = Rd (MEMSIZE);
  CpStat  = Rd (CP_STAT);
  RlcCntl = Rd (RLC_CNTL);
  LogState ("after", TRUE);
  LogHubs ("after", TRUE, TRUE);
  if ((MemSize == 0) || (MemSize == MAX_UINT32) || (CpStat != 0) || (RlcCntl != 0)) {
    FailClosed ("device not idle after MODE2 (MEMSIZE, CP_STAT or RLC_CNTL)", Attributes);
  }

  Log ("AmdIgpuReset: reset verified\n");

Done:
  mPciIo->Attributes (mPciIo, EfiPciIoAttributeOperationSet, Attributes, NULL);
}

STATIC
VOID
TryDevice (
  IN EFI_PCI_IO_PROTOCOL  *PciIo
  )
{
  UINT32  Id;

  if (mDone || EFI_ERROR (PciIo->Pci.Read (PciIo, EfiPciIoWidthUint32, 0, 1, &Id)) || (Id != IGPU_ID)) {
    return;
  }

  mDone  = TRUE;
  mPciIo = PciIo;
  Log ("AmdIgpuReset: found 1002:13c0\n");
  ResetIgpu ();
}

STATIC
VOID
EFIAPI
OnPciIo (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  EFI_HANDLE           Handle;
  UINTN                Size;
  EFI_PCI_IO_PROTOCOL  *PciIo;

  while (!mDone) {
    Size = sizeof (Handle);
    if (EFI_ERROR (gBS->LocateHandle (ByRegisterNotify, NULL, mRegistration, &Size, &Handle))) {
      break;
    }

    if (!EFI_ERROR (gBS->HandleProtocol (Handle, &gEfiPciIoProtocolGuid, (VOID **)&PciIo))) {
      TryDevice (PciIo);
    }
  }

  if (mDone) {
    gBS->CloseEvent (Event);
  }
}

EFI_STATUS
EFIAPI
AmdIgpuResetEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_HANDLE           *Handles;
  UINTN                Count;
  UINTN                Index;
  EFI_PCI_IO_PROTOCOL  *PciIo;

  mDebugCon = (IoRead8 (DEBUGCON_PORT) == DEBUGCON_MAGIC);
  Log ("AmdIgpuReset: loaded\n");
#ifdef AMD_IGPU_DIAG
  Log ("AmdIgpuReset: diagnostic build\n");
#endif

  //
  // The iGPU's PciIo normally exists already: PciBusDxe installs it before dispatching
  // option ROMs, and the GPU function is enumerated before its audio function.
  //
  if (!EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiPciIoProtocolGuid, NULL, &Count, &Handles))) {
    for (Index = 0; (Index < Count) && !mDone; Index++) {
      if (!EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiPciIoProtocolGuid, (VOID **)&PciIo))) {
        TryDevice (PciIo);
      }
    }

    gBS->FreePool (Handles);
  }

  //
  // Otherwise wait for it to appear.
  //
  if (!mDone) {
    Log ("AmdIgpuReset: 1002:13c0 not enumerated yet, waiting for it\n");
    if (!EFI_ERROR (gBS->CreateEvent (EVT_NOTIFY_SIGNAL, TPL_CALLBACK, OnPciIo, NULL, &mEvent))) {
      gBS->RegisterProtocolNotify (&gEfiPciIoProtocolGuid, mEvent, &mRegistration);
    }
  }

  return EFI_SUCCESS;
}
