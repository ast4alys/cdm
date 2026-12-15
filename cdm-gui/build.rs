// Resolve the GUI's displayed version through scripts/version.py, the single
// reader of .release.toml. Fall back to the Cargo package version when the
// script is unavailable (for example a packaged source tree without Python).

use std::collections::HashMap;
use std::env;
use std::path::Path;
use std::process::Command;

fn main() {
    println!("cargo:rerun-if-changed=../.release.toml");
    println!("cargo:rerun-if-changed=../scripts/version.py");

    if env::var("CARGO_CFG_TARGET_OS").as_deref() == Ok("windows")
        && env::var("CARGO_CFG_TARGET_ENV").as_deref() == Ok("msvc")
    {
        #[cfg(windows)]
        {
            println!("cargo:rerun-if-changed=cdm.rc");
            println!("cargo:rerun-if-changed=../resources/cdm.ico");
            // GPUI and Explorer use the first icon group in the executable.
            embed_resource::compile_for("cdm.rc", ["cdm-gui"], embed_resource::NONE)
                .manifest_optional()
                .expect("failed to compile the CDM application icon");
        }
        // GPUI imports TaskDialogIndirect, which requires Common Controls v6
        // in the executable's activation context before main runs.
        println!("cargo:rustc-link-arg=/MANIFEST:EMBED");
        println!(
            "cargo:rustc-link-arg=/MANIFESTDEPENDENCY:type='win32' \
             name='Microsoft.Windows.Common-Controls' version='6.0.0.0' \
             processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'"
        );
    }

    let manifest = env::var("CARGO_MANIFEST_DIR").unwrap_or_default();
    let script = Path::new(&manifest).join("../scripts/version.py");
    let fallback = env::var("CARGO_PKG_VERSION").unwrap_or_else(|_| "unknown".to_string());

    let fields: HashMap<String, String> = Command::new("python3")
        .arg(&script)
        .arg("show")
        .output()
        .ok()
        .filter(|output| output.status.success())
        .and_then(|output| String::from_utf8(output.stdout).ok())
        .map(|text| {
            text.lines()
                .filter_map(|line| line.split_once('='))
                .map(|(key, value)| (key.to_string(), value.to_string()))
                .collect()
        })
        .unwrap_or_default();

    let value = |key: &str, default: &str| {
        fields
            .get(key)
            .cloned()
            .unwrap_or_else(|| default.to_string())
    };

    println!(
        "cargo:rustc-env=CDM_VERSION={}",
        value("product", &fallback)
    );
    println!(
        "cargo:rustc-env=CDM_CHANNEL={}",
        value("channel", "unknown")
    );
    println!(
        "cargo:rustc-env=CDM_BUILD_COMMIT={}",
        value("build_commit", "unknown")
    );
    println!(
        "cargo:rustc-env=CDM_BUILD_DATE={}",
        value("build_date", "unknown")
    );
}
