use rpxrecomp::analysis::Program;
use rpxrecomp::rpx::{DataExports, Rpx, Shift};
use std::collections::BTreeSet;
use std::path::Path;
use std::process::Command;

#[test]
fn devkitppc_programs() {
    let out = Path::new(env!("CARGO_TARGET_TMPDIR")).join("homebrew");
    let mut build = if let Some(flake) = std::env::var_os("WIIU_FLAKE") {
        let mut nix = Command::new("nix");
        nix.arg("develop").arg(flake).args(["--command", "bash"]);
        nix
    } else {
        Command::new("bash")
    };
    let status = build
        .arg("tests/homebrew/build.sh")
        .arg(&out)
        .status()
        .unwrap();
    if status.code() == Some(77) {
        return;
    }
    assert!(status.success());
    for name in ["switch-O2", "switch-Os", "exception"] {
        let mut image = Rpx::read(&out.join(format!("{name}.rpx"))).unwrap();
        let shifts = image.place(Shift::default()).unwrap();
        image.link(&shifts, &DataExports::new()).unwrap();
        assert!(
            image.skipped_relocs.is_empty(),
            "{name}: {:?}",
            image.skipped_relocs
        );
        assert!(
            image
                .imports
                .iter()
                .any(|i| i.lib == "vpad" && i.name == "VPADRead")
        );
        assert!(!image.functions.is_empty());
        assert!(!image.relative_words.is_empty());
        let program = Program::analyze(&image, &BTreeSet::new());
        if name == "exception" {
            assert!(image.landing_pads.len() >= 2);
            assert!(
                image
                    .landing_pads
                    .values()
                    .all(|pad| program.entries.contains(pad))
            );
            let (_, code, _) = rpxrecomp::emit::emit_mixed(&image, None);
            assert!(code.contains("ppc_guest_invoke(c,"));
            assert!(code.contains("ppc_guest_longjmp(c);"));
        } else {
            assert!(
                program.switches.values().any(|cases| cases.len() == 10),
                "{name}"
            );
        }
    }
}
