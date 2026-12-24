use std::env;
use std::path::{Path, PathBuf};

fn link_mode() -> &'static str {
    if env::var("LBUG_SHARED").is_ok() {
        "dylib"
    } else {
        "static"
    }
}

fn get_target() -> String {
    env::var("PROFILE").unwrap()
}

fn link_libraries() {
    // Only export the host binary's dynamic symbol table when dynamic
    // extension loading is explicitly requested. Our fork statically links
    // builtin extensions below; unconditionally emitting `-rdynamic` forces
    // every global Rust/C++ symbol into the executable's export trie/dynsym
    // (~47.7 MiB raw on macOS nmem-server) and blocks linker dead-stripping.
    if !cfg!(windows) && link_mode() == "static" && cfg!(feature = "dynamic-extensions") {
        println!("cargo:rustc-link-arg=-rdynamic");
    }
    if cfg!(windows) && link_mode() == "dylib" {
        println!("cargo:rustc-link-lib=dylib=lbug_shared");
    } else if link_mode() == "dylib" {
        println!("cargo:rustc-link-lib={}=lbug", link_mode());
    } else if rustversion::cfg!(since(1.82)) {
        println!("cargo:rustc-link-lib=static:+whole-archive=lbug");
    } else {
        println!("cargo:rustc-link-lib=static=lbug");
    }
    if link_mode() == "static" {
        if cfg!(windows) {
            println!("cargo:rustc-link-lib=dylib=msvcrt");
            println!("cargo:rustc-link-lib=dylib=shell32");
            println!("cargo:rustc-link-lib=dylib=ole32");
        } else if cfg!(target_os = "macos") {
            println!("cargo:rustc-link-lib=dylib=c++");
        } else {
            println!("cargo:rustc-link-lib=dylib=stdc++");
        }

        for lib in [
            "utf8proc",
            "antlr4_cypher",
            "antlr4_runtime",
            "re2",
            "fastpfor",
            "parquet",
            "thrift",
            "snappy",
            "zstd",
            "miniz",
            "mbedtls",
            "brotlidec",
            "brotlicommon",
            "lz4",
            "roaring_bitmap",
            "simsimd",
            "yyjson",
        ] {
            // WHOLE-ARCHIVE IS LOAD-BEARING HERE. These are implementation
            // dependencies of liblbug AND of the builtin extension archives
            // emitted further down. A plain `static=` archive is order
            // sensitive: the linker only pulls the objects that resolve
            // symbols already undefined at the moment it walks that archive.
            // The extension archives come AFTER this list, so a plain
            // libyyjson.a is walked and discarded before
            // liblbug_json_static_extension.a asks for `yyjson_read_opts`.
            //
            // Narrowing these to `static=` (ladybug 9f90a2437) linked on
            // x86_64 but broke the linux/arm64 docker image with undefined
            // references to antlr4::*, miniz::mz_error, yyjson_read_opts and
            // yyjson_locate_pos. It held 0.10.51 back.
            //
            // The narrowing was justified as avoiding duplicate symbols from
            // host crates "notably simsimd", but there is no simsimd crate in
            // nmem-rs's dependency graph: libsimsimd.a is built by ladybug's
            // own third_party. If a real duplicate does appear, narrow that
            // ONE archive and leave the rest whole, or wrap the group in
            // -Wl,--start-group; do not narrow the list wholesale again.
            if rustversion::cfg!(since(1.82)) {
                println!("cargo:rustc-link-lib=static:+whole-archive={lib}");
            } else {
                println!("cargo:rustc-link-lib=static={lib}");
            }
        }

        // Our fork statically links builtin extensions (extension_config.cmake
        // EXTENSION_STATIC_LINK_LIST): the generated_extension_loader in
        // liblbug references their load() symbols, so the archives must be on
        // the link line too (they are staged into OUT_DIR/builtin_extensions
        // by build_bundled_cmake).
        for lib in [
            "lbug_fts_static_extension",
            "lbug_algo_static_extension",
            "lbug_json_static_extension",
            "lbug_vector_static_extension",
            "snowball",
        ] {
            if rustversion::cfg!(since(1.82)) {
                println!("cargo:rustc-link-lib=static:+whole-archive={lib}");
            } else {
                println!("cargo:rustc-link-lib=static={lib}");
            }
        }
    }
}

fn prebuilt_cmake_tree(source: &Path, profile: &str) -> Option<PathBuf> {
    println!("cargo:rerun-if-env-changed=LBUG_CMAKE_BUILD_DIR");
    let path = PathBuf::from(env::var_os("LBUG_CMAKE_BUILD_DIR")?);
    let path = path
        .canonicalize()
        .expect("prebuilt CMake directory exists");
    let cache_path = path.join("CMakeCache.txt");
    let cache = std::fs::read_to_string(&cache_path).expect("read prebuilt CMake cache");
    let entry = |name: &str| {
        cache
            .lines()
            .find_map(|line| line.strip_prefix(name))
            .unwrap_or_else(|| panic!("prebuilt CMake cache is missing {name}"))
    };
    assert_eq!(
        entry("CMAKE_BUILD_TYPE:STRING="),
        profile,
        "prebuilt CMake profile must match Cargo's profile"
    );
    assert_eq!(
        Path::new(entry("CMAKE_HOME_DIRECTORY:INTERNAL="))
            .canonicalize()
            .unwrap(),
        source.canonicalize().unwrap(),
        "prebuilt CMake source must match this crate"
    );
    println!("cargo:rerun-if-changed={}", cache_path.display());
    // Only an externally built tree is an input. Watching our own OUT_DIR/build/src
    // makes CMake's generated files invalidate the next unchanged Cargo build.
    println!("cargo:rerun-if-changed={}", path.join("src").display());
    Some(path)
}

// Cargo watches directories recursively. CMake writes archives and FTS
// dictionaries to extension/<name>/build during this very build. Watch
// each sibling instead, retaining recursive tracking inside source trees.
fn watch_extension_sources(root: &Path) {
    let mut inputs = Vec::new();
    for entry in std::fs::read_dir(root).expect("read extension directory") {
        let path = entry.expect("read extension entry").path();
        if path.is_dir() {
            for child in std::fs::read_dir(&path).expect("read extension sources") {
                let child = child.expect("read extension source");
                if child.file_name() != "build" {
                    inputs.push(child.path());
                }
            }
        } else {
            inputs.push(path);
        }
    }
    inputs.sort();
    for input in inputs {
        println!("cargo:rerun-if-changed={}", input.display());
    }
}

fn build_bundled_cmake() -> Vec<PathBuf> {
    let lbug_root = {
        let root = Path::new(&std::env::var("CARGO_MANIFEST_DIR").unwrap()).join("lbug-src");
        if root.is_symlink() || root.is_dir() {
            root
        } else {
            // If the path is not directory, this is probably an in-source build on windows where the
            // symlink is unreadable.
            Path::new(&std::env::var("CARGO_MANIFEST_DIR").unwrap()).join("../..")
        }
    };

    let mut build = cmake::Config::new(&lbug_root);
    build
        .no_build_target(true)
        .define("BUILD_SHELL", "OFF")
        .define("BUILD_SINGLE_FILE_HEADER", "OFF")
        .define("AUTO_UPDATE_GRAMMAR", "OFF");
    if cfg!(windows) {
        build.generator("Ninja");
        build.cxxflag("/EHsc");
        build.define("CMAKE_MSVC_RUNTIME_LIBRARY", "MultiThreadedDLL");
        build.define("CMAKE_POLICY_DEFAULT_CMP0091", "NEW");
    }
    if let Ok(jobs) = std::env::var("NUM_JOBS") {
        std::env::set_var("CMAKE_BUILD_PARALLEL_LEVEL", jobs);
    }
    // Cargo check and test can use different OUT_DIRs. An explicit completed
    // tree reuses the same native build without changing bundled FFI or profile.
    let prebuilt = prebuilt_cmake_tree(&lbug_root, build.get_profile());
    let watch_archives = prebuilt.is_some();
    let build_tree = prebuilt.unwrap_or_else(|| build.build().join("build"));
    watch_extension_sources(&lbug_root.join("extension"));

    let lbug_lib_path = build_tree.join("src");
    println!("cargo:rustc-link-search=native={}", lbug_lib_path.display());

    // Stage the statically-linked builtin extension archives (our fork's
    // extension_config.cmake builds them as lib<name>_static.lbug_extension
    // under <source>/extension/<name>/build) into OUT_DIR with standard
    // lib*.a names so rustc-link-lib can find them.
    let ext_lib_dir = PathBuf::from(env::var_os("OUT_DIR").unwrap()).join("builtin_extensions");
    let archives = ["fts", "algo", "json", "vector"].map(|ext| {
        let src = lbug_root
            .join("extension")
            .join(ext)
            .join("build")
            .join(format!("lib{ext}_static.lbug_extension"));
        // Only callers supplying a prebuilt tree own these archives.
        if watch_archives {
            println!("cargo:rerun-if-changed={}", src.display());
        }
        (ext, src)
    });
    // A prebuilt CMake tree can exist without the source-tree archives.
    // Report the whole missing set before changing any staged files.
    let missing: Vec<_> = archives
        .iter()
        .filter(|(_, src)| !src.is_file())
        .map(|(_, src)| src.display().to_string())
        .collect();
    assert!(
        missing.is_empty(),
        "builtin extension archives missing from the source tree (build the static extensions):\n{}",
        missing.join("\n")
    );
    std::fs::create_dir_all(&ext_lib_dir).expect("create builtin_extensions dir");
    for (ext, src) in archives {
        let dst = ext_lib_dir.join(format!("liblbug_{ext}_static_extension.a"));
        std::fs::copy(&src, &dst)
            .unwrap_or_else(|e| panic!("copy {} -> {}: {e}", src.display(), dst.display()));
    }
    println!("cargo:rustc-link-search=native={}", ext_lib_dir.display());

    // fts depends on the bundled snowball stemmer (built out-of-source).
    let snowball_dir = build_tree
        .join("extension")
        .join("fts")
        .join("third_party")
        .join("snowball");
    println!("cargo:rustc-link-search=native={}", snowball_dir.display());

    for dir in [
        "utf8proc",
        "antlr4_cypher",
        "antlr4_runtime",
        "re2",
        "brotli",
        "alp",
        "fastpfor",
        "parquet",
        "thrift",
        "snappy",
        "zstd",
        "miniz",
        "mbedtls",
        "lz4",
        "roaring_bitmap",
        "simsimd",
        "yyjson",
    ] {
        let lib_path = build_tree
            .join("third_party")
            .join(dir)
            .canonicalize()
            .unwrap_or_else(|_| {
                panic!(
                    "Could not find {}/third_party/{}",
                    build_tree.display(),
                    dir
                )
            });
        println!("cargo:rustc-link-search=native={}", lib_path.display());
    }

    vec![
        lbug_root.join("src/include"),
        build_tree.join("src"),
        build_tree.join("src/include"),
        lbug_root.join("third_party/nlohmann_json"),
        lbug_root.join("third_party/fastpfor"),
        lbug_root.join("third_party/alp/include"),
    ]
}

fn build_ffi(
    bridge_file: &str,
    out_name: &str,
    source_file: &str,
    bundled: bool,
    include_paths: &Vec<PathBuf>,
) {
    let mut build = cxx_build::bridge(bridge_file);
    build.file(source_file);

    if bundled {
        build.define("LBUG_BUNDLED", None);
    }
    if get_target() == "debug" || get_target() == "relwithdebinfo" {
        build.define("ENABLE_RUNTIME_CHECKS", "1");
    }
    if link_mode() == "static" {
        build.define("LBUG_STATIC_DEFINE", None);
    }

    build.includes(include_paths);

    println!("cargo:rerun-if-env-changed=LBUG_SHARED");

    println!("cargo:rerun-if-changed=include/lbug_rs.h");
    println!("cargo:rerun-if-changed=src/lbug_rs.cpp");
    // Note that this should match the lbug-src/* entries in the package.include list in Cargo.toml
    // Unfortunately they appear to need to be specified individually since the symlink is
    // considered to be changed each time.
    println!("cargo:rerun-if-changed=lbug-src/src");
    println!("cargo:rerun-if-changed=lbug-src/cmake");
    println!("cargo:rerun-if-changed=lbug-src/third_party");
    println!("cargo:rerun-if-changed=lbug-src/CMakeLists.txt");
    println!("cargo:rerun-if-changed=lbug-src/tools/CMakeLists.txt");

    if cfg!(windows) {
        build.flag("/std:c++20");
        build.flag("/EHsc");
        build.flag("/MD");
    } else {
        build.flag("-std=c++2a");
    }
    build.compile(out_name);
}

fn main() {
    if env::var("DOCS_RS").is_ok() {
        // Do nothing; we're just building docs and don't need the C++ library
        return;
    }

    println!("cargo:rerun-if-env-changed=LBUG_LIBRARY_DIR");
    println!("cargo:rerun-if-env-changed=LBUG_INCLUDE_DIR");
    println!("cargo:rustc-check-cfg=cfg(lbug_bundled)");
    let mut bundled = false;
    let mut include_paths =
        vec![Path::new(&std::env::var("CARGO_MANIFEST_DIR").unwrap()).join("include")];

    if let (Ok(lbug_lib_dir), Ok(lbug_include)) =
        (env::var("LBUG_LIBRARY_DIR"), env::var("LBUG_INCLUDE_DIR"))
    {
        println!("cargo:rustc-link-search=native={lbug_lib_dir}");
        println!("cargo:rustc-link-arg=-Wl,-rpath,{lbug_lib_dir}");
        include_paths.push(Path::new(&lbug_include).to_path_buf());
    } else {
        include_paths.extend(build_bundled_cmake());
        bundled = true;
        println!("cargo:rustc-cfg=lbug_bundled");
    }
    if link_mode() == "static" {
        link_libraries();
    }
    build_ffi(
        "src/ffi.rs",
        "lbug_rs",
        "src/lbug_rs.cpp",
        bundled,
        &include_paths,
    );

    if cfg!(feature = "arrow") {
        build_ffi(
            "src/ffi/arrow.rs",
            "lbug_arrow_rs",
            "src/lbug_arrow.cpp",
            bundled,
            &include_paths,
        );
    }
    if link_mode() == "dylib" {
        link_libraries();
    }
}
