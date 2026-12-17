// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
//
// Build script for omni-subop-sys.
//
// Two jobs, both pinned to the same checkout so the Rust side can never drift
// from the C ABI (see docs/微算子框架Auron适配设计方案.md 4.3.1):
//
//   1. compile src/kernel/*.cpp and the C++ half of the Auron adapter into a
//      static library linked by cargo, so no prebuilt shared object has to be
//      deployed next to the engine;
//   2. generate the bindings from the headers of that library (the kernel's
//      C ABI and the Auron adapter's) with bindgen, including the layout tests
//      that pin struct sizes and offsets.

use std::env;
use std::fs;
use std::path::{Path, PathBuf};

fn main() {
    let manifest = PathBuf::from(env::var("CARGO_MANIFEST_DIR").expect("CARGO_MANIFEST_DIR"));
    // <repo>/src/adapters/auron/omni-subop-sys -> <repo>/src
    let src_dir = manifest
        .ancestors()
        .nth(3)
        .expect("omni-subop-sys must live under <repo>/src/adapters/auron")
        .to_path_buf();
    let kernel_dir = src_dir.join("kernel");

    let header = kernel_dir.join("extract_strings_batch.h");
    assert!(
        header.is_file(),
        "micro-operator header not found: {}",
        header.display()
    );
    // <repo>/src/adapters/auron: the C++ half of the Auron adapter, which is
    // compiled with the kernel and whose entry points are bound as well.
    let adapter_dir = src_dir.join("adapters/auron");
    let adapter_header = adapter_dir.join("omni_subop_auron.h");
    let adapter_source = adapter_dir.join("omni_subop_auron.cpp");
    assert!(
        adapter_header.is_file() && adapter_source.is_file(),
        "Auron adapter sources not found under {}",
        adapter_dir.display()
    );

    compile_kernel(&kernel_dir, &adapter_source, &src_dir);
    generate_bindings(&header, &adapter_header, &src_dir);

    println!("cargo:rerun-if-changed=build.rs");
    for header in kernel_headers(&kernel_dir) {
        println!("cargo:rerun-if-changed={}", header.display());
        println!("cargo:rerun-if-changed={}", header.parent().unwrap().display());
    }
    println!("cargo:rerun-if-changed={}", adapter_header.display());
    println!("cargo:rerun-if-changed={}", adapter_source.display());
}

/// Compiles every micro-operator translation unit of the kernel, plus the
/// C++ half of the Auron adapter (it calls the kernel and implements its
/// callbacks in C++, so it has to see the same headers).
fn compile_kernel(kernel_dir: &Path, adapter_source: &Path, src_dir: &Path) {
    let mut sources: Vec<PathBuf> = fs::read_dir(kernel_dir)
        .unwrap_or_else(|e| panic!("cannot read {}: {e}", kernel_dir.display()))
        .filter_map(|entry| entry.ok())
        .map(|entry| entry.path())
        .filter(|path| path.extension().is_some_and(|ext| ext == "cpp"))
        .collect();
    sources.sort();
    assert!(
        !sources.is_empty(),
        "no micro-operator sources under {}",
        kernel_dir.display()
    );

    let mut build = cc::Build::new();
    // Engine side includes resolve as "kernel/..." / "adapters/...".
    build.cpp(true);
    build.include(src_dir);
    build.std("c++17");
    // Respect Cargo's profile (cc reads OPT_LEVEL), so debug and test builds
    // stay debuggable and release builds keep the profile's optimisation level.
    // OMNI_SUBOP_CXX_OPT_LEVEL overrides it explicitly when needed.
    println!("cargo:rerun-if-env-changed=OMNI_SUBOP_CXX_OPT_LEVEL");
    if let Ok(level) = env::var("OMNI_SUBOP_CXX_OPT_LEVEL") {
        match level.parse::<u32>() {
            Ok(level) => {
                build.opt_level(level);
            }
            Err(_) => panic!("OMNI_SUBOP_CXX_OPT_LEVEL must be a non-negative integer"),
        }
    }
    // Static consumers see plain declarations (see src/kernel/common/export.h).
    build.define("OMNI_SUBOP_STATIC", None);
    for source in sources {
        build.file(&source);
    }
    build.file(adapter_source);
    build.warnings(true);
    build.compile("omni_subop");
}

/// Generates the bindings for the C ABI entry point and its types.
fn generate_bindings(header: &Path, adapter_header: &Path, src_dir: &Path) {
    let bindings = bindgen::Builder::default()
        .header(header.to_string_lossy())
        .header(adapter_header.to_string_lossy())
        .clang_arg(format!("-I{}", src_dir.display()))
        // Only the strings-batch micro-operator surface: everything else in the
        // kernel headers is implementation detail.
        .allowlist_function("omni_subop_.*")
        .allowlist_type("OmniSubOp.*")
        .allowlist_var("OMNI_SUBOP_.*")
        // Consts keep the C integer representation: adapters and the kernel
        // exchange negative sentinels and out-of-enum values through these
        // fields, which a Rust enum would make undefined behaviour. The names
        // are already prefixed in C (OMNI_SUBOP_STRING_*), so do not let
        // bindgen prepend the enum type name.
        .default_enum_style(bindgen::EnumVariation::Consts)
        .prepend_enum_name(false)
        .derive_default(true)
        // Emits #[test] functions pinning sizeof/offsetof per type.
        .layout_tests(true)
        .generate_cstr(false)
        .generate()
        .expect("failed to generate bindings for extract_strings_batch.h");

    let out = PathBuf::from(env::var("OUT_DIR").expect("OUT_DIR")).join("bindings.rs");
    bindings
        .write_to_file(&out)
        .unwrap_or_else(|e| panic!("cannot write {}: {e}", out.display()));
}

/// Every header of the kernel tree; used for change tracking.
fn kernel_headers(kernel_dir: &Path) -> Vec<PathBuf> {
    fn walk(dir: &Path, out: &mut Vec<PathBuf>) {
        let Ok(entries) = fs::read_dir(dir) else {
            return;
        };
        for entry in entries.flatten() {
            let path = entry.path();
            if path.is_dir() {
                walk(&path, out);
            } else if path.extension().is_some_and(|ext| ext == "h") {
                out.push(path);
            }
        }
    }
    let mut out = Vec::new();
    walk(kernel_dir, &mut out);
    out
}