//! Host overrides: functions of a recompiled module whose body becomes a call to a host function,
//! and which of the module's exports the program's imports bind to.

use crate::rpx::Rpx;
use std::collections::{BTreeMap, BTreeSet};

/// coreinit.rpl of OS title 000500101000400A (SHA-256 1a14f106f6ace318...): link address and the
/// export at it. The body calls `host_<name>`. These are the scheduler, synchronization, IPC,
/// logging and memory functions the real OSProc, OSDrivers and launch code reaches; they keep
/// their state on the host or touch the per-core area at 0xFFFFFFE0.
const COREINIT: &[(u32, &str)] = &[
    (0x0200_0980, "_Exit"),
    (0x0200_307C, "OSGetSystemInfo"),
    (0x0200_5BA8, "OSAllocFromSystem"),
    (0x0200_5C3C, "OSFreeToSystem"),
    (0x0200_DFBC, "OSDynLoad_AcquireContainingModule"),
    (0x0201_0350, "OSDynLoad_Release"),
    (0x0201_284C, "COSWarn"),
    (0x0201_2904, "COSInfo"),
    (0x0201_4A68, "OSPanic"),
    (0x0201_4CFC, "OSInitEventEx"),
    (0x0201_4D38, "OSSignalEvent"),
    (0x0201_4F30, "OSWaitEvent"),
    (0x0201_4FBC, "OSResetEvent"),
    (0x0201_6E50, "OSDisableInterrupts"),
    (0x0201_6F68, "OSRestoreInterrupts"),
    (0x0201_B364, "OSInitMessageQueueEx"),
    (0x0201_B3A0, "OSSendMessage"),
    (0x0201_B688, "OSReceiveMessage"),
    (0x0201_FC1C, "OSInitRendezvous"),
    (0x0201_FC38, "OSWaitRendezvous"),
    (0x0202_4540, "OSUninterruptibleSpinLock_Acquire"),
    (0x0202_47B0, "OSUninterruptibleSpinLock_Release"),
    (0x0202_5894, "__OSCreateThreadType"),
    (0x0202_5D08, "OSResumeThread"),
    (0x0202_5E54, "OSSetThreadPriority"),
    (0x0202_5F44, "OSGetThreadPriority"),
    (0x0202_634C, "OSSleepTicks"),
    (0x0202_6710, "OSSetThreadName"),
    (0x0202_6D50, "OSGetCurrentThread"),
    (0x0202_8C84, "OSLogPrintf"),
    (0x0203_2288, "IPCBufPoolAllocate"),
    (0x0203_2338, "IPCBufPoolFree"),
    (0x0203_246C, "IOS_Open"),
    (0x0203_2810, "IOS_Close"),
    (0x0203_3758, "IOS_Ioctl"),
];

/// coreinit functions the host calls: the program's link table (`bundle_link`).
const COREINIT_LINKS: &[(u32, &str)] = &[
    (0x0201_CA68, "OSGetSystemMessageQueue"),
    // __OSCheckSystemMessages, named by its panic text; it runs the kernel message pump.
    (0x0201_DBF4, "CheckSystemMessages"),
    (0x0201_DC84, "HandleSystemMessage"),
    // Lays out the foreground bucket's regions (called by the OS init at 0x02003684).
    (0x0201_5C60, "ForegroundBucketInit"),
    // Starts the three driver action threads (called by the OS init at 0x020036BC).
    (0x0200_9C70, "DriverInit"),
    // OSDriver_Register, for the host libraries' drivers.
    (0x0200_9F9C, "DriverRegister"),
];

/// coreinit variables the host sets at process start in place of the OS init, which copies them
/// from the kernel: the program's link table (`bundle_link`).
const COREINIT_DATA_LINKS: &[(u32, &str)] = &[
    // OSGetTitleID (0x020031CC) reads both words.
    (0x1001_3C10, "TitleId"),
    // OSGetUPID (0x020031C0).
    (0x1001_3C20, "Upid"),
];

/// The data export that the data links move with.
const COREINIT_DATA_ANCHOR: (u32, &str) = (0x1006_07B0, "__OSPlatformInfo");

/// Runs at process start in place of coreinit's entry point, which would run the whole OS init
/// (fn_02003368): the system message queue init.
const COREINIT_START: u32 = 0x0201_C948;

/// With `--coreinit all`, the exports that stay on the host: the loader, whose work rpxrecomp does
/// at build time, the system arena, logging, CPU cache invalidation and register access.
/// Everything else, including the scheduler and IPC driver, runs as coreinit's own code.
const ALL_HOST_EXPORTS: &[&str] = &[
    "OSDynLoad_Acquire",
    "OSDynLoad_AcquireContainingModule",
    "OSDynLoad_Release",
    "OSDynLoad_IsModuleLoaded",
    "OSDynLoad_FindExport",
    "OSDynLoad_SetAllocator",
    "OSAllocFromSystem",
    "OSFreeToSystem",
    "OSReport",
    "OSReportVerbose",
    "OSReportInfo",
    "OSReportWarn",
    "COSWarn",
    "COSError",
    "COSInfo",
    "COSVerbose",
    "OSLogPrintf",
    "OSPanic",
    "DCInvalidateRange",
    "OSReadRegister16",
    "OSWriteRegister16",
];

/// With `--coreinit all`, functions without an export that the host replaces.
const ALL_HOST_FUNCTIONS: &[(u32, &str)] = &[
    // Moves r1 to the core's scheduler stack and jumps to pick-next (0x02022038) with LR = 0; its
    // only caller is the reschedule path at 0x02020EB4.
    (0x0200_8998, "SwitchStack"),
    // The poll for kernel messages; in the idle loop (0x02021EF4) it also waits for work here.
    (0x0201_DB00, "IdlePoll"),
    // The loader init (OSDynLoad_InitFromCoreInit), which reaches loader.elf. It returns the RPX's
    // entry point to coreinit's entry, which calls it.
    (0x0200_EBE4, "LoaderInit"),
];

/// With `--coreinit all`, coreinit functions and variables the host reaches.
const ALL_LINKS: &[(u32, &str)] = &[
    // The kernel message pump with no current thread, as the idle poll runs it (0x0201DB54).
    (0x0201_D46C, "PumpKernelMessages"),
    // The pump with a current thread, as the poll runs it from a thread (0x0201DB68).
    (0x0201_D13C, "PumpThreadMessages"),
    // C++ static init, which the loader init calls with (0, 0, 0) before the libraries' entry
    // points (0x0200F2EC).
    (0x0200_08C8, "StaticInit"),
    // OSDriver_Register, for the host libraries' drivers.
    (0x0200_9F9C, "DriverRegister"),
];
/// With `--coreinit all`, coreinit exports the host calls by name: the default heaps' setup for the
/// loader init, the thread functions behind the host's system threads, and the mutex functions
/// GX2's swaps wait with. The loader init also allocates its list of modules.
const ALL_EXPORT_LINKS: &[&str] = &[
    "CoreInitDefaultHeap",
    "MEMSetBaseHeapHandle",
    "OSCreateThreadType",
    "OSSetThreadName",
    "OSResumeThread",
    "OSSleepTicks",
    "OSInitMutex",
    "OSLockMutex",
    "OSUnlockMutex",
    "OSAllocFromSystem",
];
const ALL_DATA_LINKS: &[(u32, &str)] = &[
    // Set at the end of the main core's OS init (0x020036C8); the idle poll checks it.
    (0x1001_3C28, "MessagesReady"),
    // The address of the kernel's notification word (system call 0x2700, 0x0201C9F0).
    (0x1009_8CC8, "KernelNotify"),
    // The MEM1, foreground and MEM2 default heap handles that CoreInitDefaultHeap and a program's
    // __preinit_user fill in (0x0200EAC8-0x0200EAD8).
    (0x1003_AFD8, "DefaultHeaps"),
    // __OSDynLoad_gTLSHeader, the number of modules with thread-local variables, and the first of
    // the loader's module records. __tls_get_addr reads both (0x0200C00C, 0x0200C170).
    (0x1007_E754, "TlsHeader"),
    (0x1008_1018, "ModuleList"),
];

/// How much of coreinit a program runs recompiled (`--coreinit`).
pub enum Coreinit {
    /// Its process and switch code, with the listed exports bound and the scheduler on the host.
    Exports(Vec<String>),
    /// All of it, with its own OS init and scheduler over the kernel stand-in.
    All,
}

impl Coreinit {
    pub fn parse(list: &str) -> Coreinit {
        if list == "all" {
            return Coreinit::All;
        }
        let exports = list.split(',').filter(|e| !e.is_empty());
        Coreinit::Exports(exports.map(String::from).collect())
    }

    pub fn binds(&self, export: &str) -> bool {
        match self {
            Coreinit::Exports(bound) => bound.iter().any(|e| e == export),
            Coreinit::All => true,
        }
    }
}

/// How the emitter changes one module.
#[derive(Default)]
pub struct Overrides {
    /// Function entry to host function name.
    pub functions: BTreeMap<u32, String>,
    /// Guest function entries that can be redirected at runtime.
    pub hooks: BTreeSet<u32>,
    /// The exports imports may bind to; all of them when `None`.
    pub bound: Option<BTreeSet<String>>,
    /// Replaces the module's entry point.
    pub start: Option<u32>,
    /// Named function and variable addresses for the host.
    pub links: Vec<(String, u32)>,
    /// Functions whose callers resume where they called them when the context they saved is loaded
    /// (`OSSaveContext`).
    pub save_points: BTreeSet<u32>,
}

impl Overrides {
    // Only the GamePad virtual surround processor runs as guest code. AX and its hardware
    // initialization stay with the host mixer.
    pub fn snd_core(rpx: &Rpx) -> Result<Self, String> {
        let mut result = Self::default();
        result.functions.insert(rpx.entry, "SoundEntry".into());
        let mut bound = BTreeSet::new();
        for export in &rpx.exports {
            if export.is_func && export.name.starts_with("DRCVS_") {
                bound.insert(export.name.clone());
                if matches!(export.name.as_str(), "DRCVS_Initialize" | "DRCVS_Quit") {
                    result.links.push((export.name.clone(), export.addr));
                }
            }
        }
        if result.links.len() != 2 {
            return Err("snd_core lacks the DRCVS lifecycle exports".into());
        }
        result.bound = Some(bound);
        Ok(result)
    }

    /// The addresses the host replaces or calls. Those of variables are not in the code, which
    /// leaves them out of the functions.
    pub fn entries(&self) -> BTreeSet<u32> {
        let links = self.links.iter().map(|&(_, addr)| addr);
        let functions = self.functions.keys().copied();
        functions
            .chain(links)
            .chain(self.start)
            .chain(self.hooks.iter().copied())
            .collect()
    }

    pub fn binds(&self, export: &str) -> bool {
        self.bound
            .as_ref()
            .is_none_or(|bound| bound.contains(export))
    }

    pub fn tcl(rpx: &Rpx) -> Result<Overrides, String> {
        // The three internal callbacks belong to tcl.rpl fd2dee99. Check exported
        // anchors on either side before relocating them.
        let create = rpx
            .exports
            .iter()
            .find(|e| e.is_func && e.name == "AddrCreate")
            .ok_or("tcl has no AddrCreate export")?;
        let shift = create.addr.wrapping_sub(0x0200_1F84);
        for (name, address) in [
            ("TCLGetInfo", 0x0200_E2B0u32),
            ("TCLSubmitToRing", 0x0200_D070),
        ] {
            if !rpx
                .exports
                .iter()
                .any(|e| e.is_func && e.name == name && e.addr == address.wrapping_add(shift))
            {
                return Err(format!("unsupported tcl.rpl layout at {name}"));
            }
        }
        let mut overrides = Overrides::default();
        for export in &rpx.exports {
            if !export.is_func || !export.name.starts_with("TCL") {
                continue;
            }
            let host = match export.name.as_str() {
                "TCLSubmitToRing"
                | "TCLReadTimestamp"
                | "TCLWaitTimestamp"
                | "TCLReadRegister"
                | "TCLWriteRegister"
                | "TCLGetInfo"
                | "TCLIHRegister"
                | "TCLIHUnregister"
                | "TCLIHEnableInterrupt"
                | "TCLReset"
                | "TCLSetTimeout"
                | "TCLSetHangWait"
                | "TCLSetIHThreadPriority" => &export.name,
                _ => "TCLUnsupported",
            };
            overrides.functions.insert(export.addr, host.into());
        }
        overrides.functions.insert(rpx.entry, "TCLEntry".into());
        overrides.links.push(("RealGX2".into(), rpx.entry));
        for (name, addr) in [
            ("AddrCreate", 0x0200_1F84u32),
            ("AddrAlloc", 0x0200_E900),
            ("AddrFree", 0x0200_E928),
            ("AddrDebug", 0x0200_E94C),
        ] {
            overrides
                .links
                .push((name.into(), addr.wrapping_add(shift)));
        }
        Ok(overrides)
    }

    /// The overrides for coreinit, relocated to where it was loaded. Each overridden address must
    /// hold the export the table names, which also checks that this is the coreinit.rpl the table
    /// was made from.
    pub fn coreinit(rpx: &Rpx, coreinit: &Coreinit) -> Result<Overrides, String> {
        let export = |name: &str| rpx.exports.iter().find(|e| e.is_func && e.name == name);
        let mut shift = None;
        for &(link, name) in COREINIT {
            let addr = export(name)
                .ok_or_else(|| format!("coreinit has no export {name}"))?
                .addr;
            if *shift.get_or_insert(addr.wrapping_sub(link)) != addr.wrapping_sub(link) {
                return Err(format!(
                    "coreinit does not match the override table: {name} is at {addr:#x}, not {link:#x} moved like the others"
                ));
            }
        }
        let shift = shift.unwrap_or(0);
        let (anchor_link, anchor) = COREINIT_DATA_ANCHOR;
        let data_shift = rpx
            .exports
            .iter()
            .find(|e| !e.is_func && e.name == anchor)
            .ok_or_else(|| format!("coreinit has no data export {anchor}"))?
            .addr
            .wrapping_sub(anchor_link);
        let code = |links: &[(u32, &str)]| -> Vec<(u32, String)> {
            links
                .iter()
                .map(|&(link, name)| (link.wrapping_add(shift), name.to_string()))
                .collect()
        };
        let data = |links: &[(u32, &str)]| -> Vec<(u32, String)> {
            links
                .iter()
                .map(|&(link, name)| (link.wrapping_add(data_shift), name.to_string()))
                .collect()
        };
        let bound = match coreinit {
            Coreinit::Exports(bound) => bound,
            Coreinit::All => {
                let mut functions = BTreeMap::new();
                for &name in ALL_HOST_EXPORTS {
                    let addr = export(name)
                        .ok_or_else(|| format!("coreinit has no export {name}"))?
                        .addr;
                    functions.insert(addr, name.to_string());
                }
                functions.extend(code(ALL_HOST_FUNCTIONS));
                let save_context = export("OSSaveContext")
                    .ok_or("coreinit has no export OSSaveContext")?
                    .addr;
                let mut links: Vec<(String, u32)> = code(ALL_LINKS)
                    .into_iter()
                    .chain(data(ALL_DATA_LINKS))
                    .map(|(addr, name)| (name, addr))
                    .collect();
                links.push(("CoreinitEntry".into(), rpx.entry));
                for &name in ALL_EXPORT_LINKS {
                    let addr = export(name)
                        .ok_or_else(|| format!("coreinit has no export {name}"))?
                        .addr;
                    links.push((name.into(), addr));
                }
                return Ok(Overrides {
                    hooks: BTreeSet::new(),
                    functions,
                    bound: None,
                    start: None,
                    links,
                    save_points: BTreeSet::from([save_context]),
                });
            }
        };
        let mut functions: BTreeMap<_, _> = code(COREINIT).into_iter().collect();
        for name in bound {
            let Some(entry) = rpx.exports.iter().find(|e| &e.name == name) else {
                return Err(format!("coreinit has no export {name}"));
            };
            if name == "DCInvalidateRange" && entry.is_func {
                functions.insert(entry.addr, name.clone());
            }
        }
        Ok(Overrides {
            hooks: BTreeSet::new(),
            functions,
            bound: Some(bound.iter().cloned().collect()),
            start: Some(COREINIT_START.wrapping_add(shift)),
            links: code(COREINIT_LINKS)
                .into_iter()
                .chain(data(COREINIT_DATA_LINKS))
                .map(|(addr, name)| (name, addr))
                .collect(),
            save_points: BTreeSet::new(),
        })
    }
}

#[cfg(test)]
pub(crate) mod tests {
    use super::*;
    use crate::rpx::Export;

    fn coreinit_exports(shift: u32, data_shift: u32) -> Rpx {
        let mut rpx = Rpx::from_code(0x0200_0000, 0x0200_0000, &[0x4E80_0020]);
        rpx.exports = COREINIT
            .iter()
            .map(|&(link, name)| Export {
                name: name.into(),
                addr: link + shift,
                is_func: true,
            })
            .collect();
        rpx.exports.push(Export {
            name: COREINIT_DATA_ANCHOR.1.into(),
            addr: COREINIT_DATA_ANCHOR.0 + data_shift,
            is_func: false,
        });
        rpx
    }

    #[test]
    fn sound_keeps_ax_on_the_host() {
        let mut rpx = Rpx::from_code(0x0200_0000, 0x0200_0000, &[0x4E80_0020]);
        assert!(Overrides::snd_core(&rpx).is_err());
        for (i, name) in ["AXInit", "DRCVS_Initialize", "DRCVS_Quit", "DRCVS_Process"]
            .iter()
            .enumerate()
        {
            rpx.exports.push(Export {
                addr: 0x0200_0100 + i as u32 * 4,
                name: (*name).into(),
                is_func: true,
            });
        }
        let sound = Overrides::snd_core(&rpx).unwrap();
        assert_eq!(sound.functions[&rpx.entry], "SoundEntry");
        assert!(!sound.binds("AXInit"));
        assert!(sound.binds("DRCVS_Process"));
        assert_eq!(sound.links.len(), 2);
    }

    pub(crate) fn tcl_exports() -> Rpx {
        let mut rpx = Rpx::from_code(0x0300_0000, 0x0300_01C0, &[0x4E80_0020; 3]);
        for (addr, name) in [
            (0x0300_1FE4, "AddrComputeSurfaceInfo"),
            (0x0300_1F84, "AddrCreate"),
            (0x0300_E2B0, "TCLGetInfo"),
            (0x0300_D070, "TCLSubmitToRing"),
        ] {
            rpx.exports.push(Export {
                addr,
                name: name.into(),
                is_func: true,
            });
        }
        rpx
    }

    #[test]
    fn tcl_overrides_hardware_and_preserves_addrlib() {
        let mut rpx = tcl_exports();
        let overrides = Overrides::tcl(&rpx).unwrap();
        assert_eq!(overrides.functions[&rpx.entry], "TCLEntry");
        assert_eq!(overrides.functions[&0x0300_D070], "TCLSubmitToRing");
        assert!(!overrides.functions.contains_key(&0x0300_1FE4));
        assert!(overrides.links.contains(&("AddrAlloc".into(), 0x0300_E900)));
        rpx.exports[1].addr += 4;
        assert!(Overrides::tcl(&rpx).is_err());
        assert!(overrides.binds("AddrComputeSurfaceInfo"));
    }

    #[test]
    fn coreinit_overrides_move_with_the_module() {
        let overrides = Overrides::coreinit(
            &coreinit_exports(0x0080_0000, 0x0010_0000),
            &Coreinit::Exports(vec!["OSPanic".into()]),
        )
        .expect("matching exports");
        assert_eq!(overrides.functions[&0x0281_4A68], "OSPanic");
        assert_eq!(overrides.start, Some(0x0281_C948));
        let link = |name: &str| overrides.links.iter().find(|l| l.0 == name).map(|l| l.1);
        assert_eq!(link("ForegroundBucketInit"), Some(0x0281_5C60));
        assert_eq!(link("Upid"), Some(0x1011_3C20));
        assert!(overrides.binds("OSPanic") && !overrides.binds("OSReport"));
        assert!(Overrides::default().binds("OSReport"));
        assert!(overrides.save_points.is_empty());
    }

    pub(crate) fn all_coreinit_exports() -> Rpx {
        let mut rpx = coreinit_exports(0x0080_0000, 0x0010_0000);
        let names = ALL_HOST_EXPORTS
            .iter()
            .chain(ALL_EXPORT_LINKS)
            .chain(&["OSSaveContext"]);
        for (n, name) in names.enumerate() {
            if !rpx.exports.iter().any(|e| e.name == *name) {
                rpx.exports.push(Export {
                    name: name.to_string(),
                    addr: 0x0300_0000 + 4 * n as u32,
                    is_func: true,
                });
            }
        }
        rpx
    }

    #[test]
    fn all_of_coreinit_uses_host_services_and_guest_scheduling() {
        let rpx = all_coreinit_exports();
        let save_context = rpx
            .exports
            .iter()
            .find(|e| e.name == "OSSaveContext")
            .unwrap()
            .addr;
        let overrides = Overrides::coreinit(&rpx, &Coreinit::All).expect("matching exports");
        let invalidate = rpx
            .exports
            .iter()
            .find(|e| e.name == "DCInvalidateRange")
            .unwrap();
        assert_eq!(overrides.functions[&invalidate.addr], "DCInvalidateRange");
        let selected = Overrides::coreinit(&rpx, &Coreinit::Exports(vec![invalidate.name.clone()]))
            .expect("selected export");
        assert_eq!(selected.functions[&invalidate.addr], "DCInvalidateRange");
        assert_eq!(overrides.functions[&0x0280_8998], "SwitchStack");
        assert_eq!(overrides.functions[&0x0281_4A68], "OSPanic");
        assert!(
            !overrides
                .functions
                .values()
                .any(|name| name == "OSWaitEvent")
        );
        assert!(!overrides.functions.values().any(|name| name == "IOS_Open"));
        assert_eq!(overrides.start, None);
        assert!(overrides.binds("OSWaitEvent"));
        let link = |name: &str| overrides.links.iter().find(|l| l.0 == name).map(|l| l.1);
        assert_eq!(link("CoreinitEntry"), Some(rpx.entry));
        assert_eq!(link("DefaultHeaps"), Some(0x1013_AFD8));
        assert_eq!(overrides.save_points, BTreeSet::from([save_context]));
    }

    #[test]
    fn coreinit_overrides_reject_another_build() {
        let mut rpx = coreinit_exports(0, 0);
        rpx.exports[1].addr += 4;
        let none = Coreinit::Exports(Vec::new());
        assert!(Overrides::coreinit(&rpx, &none).is_err());
        let unknown = Coreinit::Exports(vec!["NoSuchExport".into()]);
        assert!(Overrides::coreinit(&coreinit_exports(0, 0), &unknown).is_err());
        let mut rpx = coreinit_exports(0, 0);
        rpx.exports.pop();
        assert!(Overrides::coreinit(&rpx, &none).is_err());
    }
}
