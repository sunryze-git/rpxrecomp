//! Host overrides: functions of a recompiled module whose body becomes a call to a host function,
//! and which of the module's exports the program's imports bind to.

use crate::rpx::Rpx;
use std::collections::{BTreeMap, BTreeSet};

/// The exports of coreinit.rpl of OS title 000500101000400A (SHA-256 1a14f106f6ace318...) that stay
/// on the host, at their link addresses: the loader, whose work rpxrecomp does at build time, the
/// system arena, logging, CPU cache invalidation and register access. Everything else, including the
/// scheduler and IPC driver, runs as coreinit's own code. The body calls `host_<name>`.
const HOST_EXPORTS: &[(u32, &str)] = &[
    (0x0200_5BA8, "OSAllocFromSystem"),
    (0x0200_5C3C, "OSFreeToSystem"),
    (0x0200_7B5C, "DCInvalidateRange"),
    (0x0200_8C2C, "OSReadRegister16"),
    (0x0200_8C88, "OSWriteRegister16"),
    (0x0200_B3E8, "OSDynLoad_SetAllocator"),
    (0x0200_DFB4, "OSDynLoad_Acquire"),
    (0x0200_DFBC, "OSDynLoad_AcquireContainingModule"),
    (0x0200_E19C, "OSDynLoad_IsModuleLoaded"),
    (0x0200_F428, "OSDynLoad_FindExport"),
    (0x0201_0350, "OSDynLoad_Release"),
    (0x0201_27C0, "COSError"),
    (0x0201_284C, "COSWarn"),
    (0x0201_2904, "COSInfo"),
    (0x0201_29BC, "COSVerbose"),
    (0x0201_2A78, "OSReportWarn"),
    (0x0201_2B1C, "OSReportInfo"),
    (0x0201_2BC8, "OSReportVerbose"),
    (0x0201_2C74, "OSReport"),
    (0x0201_4A68, "OSPanic"),
    (0x0202_8C84, "OSLogPrintf"),
];

/// Exports that are only checked: they lie around the internal addresses that no host export is near.
const CHECKED_EXPORTS: &[(u32, &str)] = &[
    (0x0200_0980, "_Exit"),
    (0x0200_307C, "OSGetSystemInfo"),
    (0x0201_B364, "OSInitMessageQueueEx"),
    (0x0201_B688, "OSReceiveMessage"),
    (0x0201_FC1C, "OSInitRendezvous"),
];

/// The data export that the data links move with.
const COREINIT_DATA_ANCHOR: (u32, &str) = (0x1006_07B0, "__OSPlatformInfo");

/// Functions without an export that the host replaces.
const HOST_FUNCTIONS: &[(u32, &str)] = &[
    // Moves r1 to the core's scheduler stack and jumps to pick-next (0x02022038) with LR = 0; its
    // only caller is the reschedule path at 0x02020EB4.
    (0x0200_8998, "SwitchStack"),
    // The poll for kernel messages; in the idle loop (0x02021EF4) it also waits for work here.
    (0x0201_DB00, "IdlePoll"),
    // The loader init (OSDynLoad_InitFromCoreInit), which reaches loader.elf. It returns the RPX's
    // entry point to coreinit's entry, which calls it.
    (0x0200_EBE4, "LoaderInit"),
];

/// coreinit functions the host reaches.
const LINKS: &[(u32, &str)] = &[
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

/// coreinit exports the host calls by name: the default heaps' setup for the loader init, the thread
/// functions behind the host's system threads, and the mutex functions GX2's swaps wait with. The
/// loader init also allocates its list of modules.
const EXPORT_LINKS: &[&str] = &[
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

/// coreinit variables the host reaches.
const DATA_LINKS: &[(u32, &str)] = &[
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

/// How the emitter changes one module.
#[derive(Default)]
pub struct Overrides {
    /// Function entry to host function name.
    pub functions: BTreeMap<u32, String>,
    /// Guest function entries that can be redirected at runtime.
    pub hooks: BTreeSet<u32>,
    /// The exports imports may bind to; all of them when `None`.
    pub bound: Option<BTreeSet<String>>,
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

    /// The overrides for coreinit, relocated to where it was loaded. Each export the tables name
    /// must be at its link address moved like the others, which checks that this is the
    /// coreinit.rpl they were made from.
    pub fn coreinit(rpx: &Rpx) -> Result<Overrides, String> {
        let export = |name: &str| {
            rpx.exports
                .iter()
                .find(|e| e.is_func && e.name == name)
                .map(|e| e.addr)
                .ok_or_else(|| format!("coreinit has no export {name}"))
        };
        let mut shift = None;
        for &(link, name) in HOST_EXPORTS.iter().chain(CHECKED_EXPORTS) {
            let addr = export(name)?;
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
        let functions = HOST_EXPORTS
            .iter()
            .chain(HOST_FUNCTIONS)
            .map(|&(link, name)| (link.wrapping_add(shift), name.into()))
            .collect();
        let code = LINKS
            .iter()
            .map(|&(link, name)| (name.into(), link.wrapping_add(shift)));
        let data = DATA_LINKS
            .iter()
            .map(|&(link, name)| (name.into(), link.wrapping_add(data_shift)));
        let mut links: Vec<(String, u32)> = code.chain(data).collect();
        links.push(("CoreinitEntry".into(), rpx.entry));
        for &name in EXPORT_LINKS {
            links.push((name.into(), export(name)?));
        }
        Ok(Overrides {
            functions,
            links,
            save_points: BTreeSet::from([export("OSSaveContext")?]),
            ..Overrides::default()
        })
    }
}

#[cfg(test)]
pub(crate) mod tests {
    use super::*;
    use crate::rpx::Export;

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

    /// A coreinit with the exports the overrides read, moved from their link addresses.
    pub(crate) fn coreinit_exports() -> Rpx {
        let (shift, data_shift) = (0x0080_0000, 0x0010_0000);
        let mut rpx = Rpx::from_code(0x0200_0000, 0x0200_0000, &[0x4E80_0020]);
        rpx.exports = HOST_EXPORTS
            .iter()
            .chain(CHECKED_EXPORTS)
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
        for (n, name) in EXPORT_LINKS.iter().chain(&["OSSaveContext"]).enumerate() {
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
    fn coreinit_overrides_move_with_the_module() {
        let rpx = coreinit_exports();
        let overrides = Overrides::coreinit(&rpx).expect("matching exports");
        assert_eq!(overrides.functions[&0x0280_8998], "SwitchStack");
        assert_eq!(overrides.functions[&0x0281_4A68], "OSPanic");
        assert_eq!(overrides.functions[&0x0280_7B5C], "DCInvalidateRange");
        assert!(
            !overrides
                .functions
                .values()
                .any(|name| name == "OSReceiveMessage")
        );
        assert!(overrides.binds("OSReceiveMessage"));
        let link = |name: &str| overrides.links.iter().find(|l| l.0 == name).map(|l| l.1);
        assert_eq!(link("PumpKernelMessages"), Some(0x0281_D46C));
        assert_eq!(link("CoreinitEntry"), Some(rpx.entry));
        assert_eq!(link("DefaultHeaps"), Some(0x1013_AFD8));
        let save_context = rpx.exports.iter().find(|e| e.name == "OSSaveContext");
        assert_eq!(
            overrides.save_points,
            BTreeSet::from([save_context.unwrap().addr])
        );
    }

    #[test]
    fn coreinit_overrides_reject_another_build() {
        let moved = |name: &'static str| {
            move |exports: &mut Vec<Export>| {
                exports.iter_mut().find(|e| e.name == name).unwrap().addr += 4;
            }
        };
        let without = |name: &'static str| {
            move |exports: &mut Vec<Export>| exports.retain(|e| e.name != name)
        };
        let changes: [Box<dyn Fn(&mut Vec<Export>)>; 4] = [
            Box::new(moved("OSPanic")),
            Box::new(moved("OSReceiveMessage")),
            Box::new(without("OSLogPrintf")),
            Box::new(without(COREINIT_DATA_ANCHOR.1)),
        ];
        for change in changes {
            let mut rpx = coreinit_exports();
            change(&mut rpx.exports);
            assert!(Overrides::coreinit(&rpx).is_err());
        }
    }
}
