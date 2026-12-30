//! The tables of a bundle as LLVM IR data, laid out as runtime/recomp_abi.h declares them.

use crate::emit::{Module, module_names};
use std::collections::BTreeSet;
use std::fmt::Write as _;

/// An IR string constant of `text`, which can come from a file, with its terminating zero.
fn string(text: &str) -> (usize, String) {
    let mut literal = String::from("c\"");
    for byte in text.bytes().chain([0]) {
        if byte.is_ascii_alphanumeric() {
            literal.push(byte as char);
        } else {
            write!(literal, "\\{byte:02X}").unwrap();
        }
    }
    literal.push('"');
    (text.len() + 1, literal)
}

#[derive(Default)]
struct Tables {
    ir: String,
    strings: usize,
}

impl Tables {
    /// A pointer to a string.
    fn text(&mut self, text: &str) -> String {
        let (len, literal) = string(text);
        let name = format!("@text_{}", self.strings);
        self.strings += 1;
        writeln!(
            self.ir,
            "{name} = private unnamed_addr constant [{len} x i8] {literal}"
        )
        .unwrap();
        format!("ptr {name}")
    }

    /// An array of structures. Returns the fields for its address and length.
    fn array(&mut self, name: &str, layout: &str, rows: &[String]) -> [String; 2] {
        let count = format!("i32 {}", rows.len());
        if rows.is_empty() {
            return ["ptr null".into(), count];
        }
        writeln!(
            self.ir,
            "@recomp_{name} = internal constant [{} x {layout}] [",
            rows.len()
        )
        .unwrap();
        for (n, row) in rows.iter().enumerate() {
            let comma = if n + 1 < rows.len() { "," } else { "" };
            writeln!(self.ir, "  {layout} {{ {row} }}{comma}").unwrap();
        }
        self.ir.push_str("]\n");
        [format!("ptr @recomp_{name}"), count]
    }
}

/// The `RECOMP_ABI_VERSION` of the headers this translator was built with.
fn abi_version() -> &'static str {
    let header = include_str!("../runtime/recomp_abi.h");
    let version = header.split_once("#define RECOMP_ABI_VERSION ").unwrap().1;
    version.lines().next().unwrap()
}

/// The bytes that relocations and patches changed in each section, as (section, offset, length,
/// offset in the byte table), and that byte table.
fn fixups(modules: &[Module]) -> (Vec<String>, Vec<u8>) {
    let (mut rows, mut bytes) = (Vec::new(), Vec::new());
    let sections = modules
        .iter()
        .flat_map(|m| m.program.rpx.sections.iter().filter(|s| s.is_loaded()));
    for (index, section) in sections.enumerate() {
        let from_file = section.file_section_index.is_some();
        let original = |i: usize| match section.raw_data.get(i) {
            Some(&byte) if from_file => byte,
            _ => 0,
        };
        let mut i = 0;
        while i < section.data.len() {
            let start = i;
            while i < section.data.len() && section.data[i] != original(i) {
                i += 1;
            }
            if i > start {
                rows.push(format!(
                    "i32 {index}, i32 {start}, i32 {}, i32 {}",
                    i - start,
                    bytes.len()
                ));
                bytes.extend_from_slice(&section.data[start..i]);
            } else {
                i += 1;
            }
        }
    }
    (rows, bytes)
}

pub const MEMORY: &str = "@ir_mem_base = hidden constant ptr inttoptr (i64 @GUEST_BASE@ to ptr)\n";

/// Writes recomp_tables.ll. recomp.mk fills in what depends on the target: `@GUEST_BASE@`, `@ARCH@`,
/// `@LEVEL@` and `@BUILD_ID@`, which no string can contain.
pub fn write(modules: &[Module], hooks: &BTreeSet<u32>, title_id: u64) -> String {
    let main = modules[0].program.rpx;
    let names = module_names(modules);
    let mut t = Tables::default();
    t.ir.push_str("declare void @hle_dispatch(ptr, i32)\n");

    let mut imports = Vec::new();
    for (index, module) in modules.iter().enumerate() {
        for (n, import) in module.program.rpx.imports.iter().enumerate() {
            let symbol = format!("@imp_{}_{n}", names[index]);
            writeln!(
                t.ir,
                "define hidden void {symbol}(ptr %c) {{\n  \
                 tail call void @hle_dispatch(ptr %c, i32 {})\n  ret void\n}}",
                module.import_base + n
            )
            .unwrap();
            let (lib, name) = (t.text(&import.lib), t.text(&import.name));
            imports.push(format!(
                "i32 {index}, {lib}, {name}, i32 {}, i32 {}, ptr {symbol}",
                import.addr, import.is_func as u32
            ));
        }
    }

    let mut functions = Vec::new();
    for function in modules.iter().flat_map(|m| &m.program.functions) {
        let entry = function.entry;
        writeln!(t.ir, "declare hidden void @fn_{entry:08X}(ptr)").unwrap();
        functions.push(format!("i32 {entry}, ptr @fn_{entry:08X}"));
    }
    let mut hook_rows = Vec::new();
    for addr in hooks {
        writeln!(
            t.ir,
            "declare hidden void @fn_orig_{addr:08X}(ptr)\n\
             @hook_slot_{addr:08X} = external hidden global ptr"
        )
        .unwrap();
        hook_rows.push(format!(
            "i32 {addr}, ptr @fn_orig_{addr:08X}, ptr @hook_slot_{addr:08X}"
        ));
    }

    let (mut module_rows, mut exports, mut sections, mut links) = (vec![], vec![], vec![], vec![]);
    for (index, module) in modules.iter().enumerate() {
        let rpx = module.program.rpx;
        let (name, hash) = (t.text(&module.name), t.text(&rpx.sha256));
        let start = module.overrides.start.unwrap_or(rpx.entry);
        module_rows.push(format!("{name}, i32 {start}, {hash}"));
        for export in rpx
            .exports
            .iter()
            .filter(|e| module.overrides.binds(&e.name))
        {
            let name = t.text(&export.name);
            exports.push(format!(
                "i32 {index}, {name}, i32 {}, i32 {}",
                export.addr, export.is_func as u32
            ));
        }
        for section in rpx.sections.iter().filter(|s| s.is_loaded()) {
            let name = t.text(&section.name);
            sections.push(format!(
                "{name}, i32 {index}, i32 {}, i32 {}, i32 {}, i32 {}, i32 {}",
                section.addr,
                section.size,
                section.flags,
                section.file_section_index.map_or(-1, |i| i as i32),
                section.data.len()
            ));
        }
        for (name, addr) in &module.overrides.links {
            let name = t.text(name);
            links.push(format!("{name}, i32 {addr}"));
        }
    }
    let (fixup_rows, fixup_bytes) = fixups(modules);

    let mut fields = vec![format!("i32 {}", abi_version())];
    fields.extend(t.array("modules", "{ ptr, i32, ptr }", &module_rows));
    fields.extend(t.array("exports", "{ i32, ptr, i32, i32 }", &exports));
    fields.extend(t.array("imports", "{ i32, ptr, ptr, i32, i32, ptr }", &imports));
    fields.extend(t.array("funcs", "{ i32, ptr }", &functions));
    fields.extend(t.array("hooks", "{ i32, ptr, ptr }", &hook_rows));
    fields.extend(t.array(
        "sections",
        "{ ptr, i32, i32, i32, i32, i32, i32 }",
        &sections,
    ));
    fields.extend(t.array("fixups", "{ i32, i32, i32, i32 }", &fixup_rows));
    if fixup_bytes.is_empty() {
        fields.push("ptr null".into());
    } else {
        write!(
            t.ir,
            "@recomp_fixup_bytes = internal constant [{} x i8] c\"",
            fixup_bytes.len()
        )
        .unwrap();
        for byte in &fixup_bytes {
            write!(t.ir, "\\{byte:02X}").unwrap();
        }
        t.ir.push_str("\"\n");
        fields.push("ptr @recomp_fixup_bytes".into());
    }
    fields.extend(t.array("links", "{ ptr, i32 }", &links));
    for value in [
        main.entry,
        main.sda_base,
        main.sda2_base,
        main.stack_size,
        main.sdk_version,
    ] {
        fields.push(format!("i32 {value}"));
    }
    fields.push(format!("i64 {title_id}"));
    fields.push("i64 @GUEST_BASE@".into());
    for state in [
        "ppc_code_table",
        "ppc_code_base",
        "ppc_code_size",
        "ppc_reserve_versions",
        "ppc_gather_pipes",
    ] {
        fields.push(format!("ptr @{state}"));
    }
    let layout: Vec<&str> = fields
        .iter()
        .map(|field| field.split_once(' ').unwrap().0)
        .collect();

    // The runtime fills in the code table and the gather pipes. The reservations are state of this bundle.
    writeln!(
        t.ir,
        "@ppc_code_table = hidden global ptr null\n\
         @ppc_code_base = hidden global i32 0\n\
         @ppc_code_size = hidden global i32 0\n\
         @ppc_reserve_versions = hidden global [4096 x i32] zeroinitializer\n\
         @ppc_gather_pipes = hidden global ptr null\n\
         @recomp_bundle = dllexport constant {{ {} }} {{\n  {}\n}}\n\
         @recomp_@ARCH@_level = dllexport constant i32 @LEVEL@\n\
         @recomp_build_id = dllexport constant [65 x i8] c\"@BUILD_ID@\\00\"",
        layout.join(", "),
        fields.join(",\n  ")
    )
    .unwrap();
    t.ir
}
