# Local dependencies for Mesa 26.3.1. No Meson subprojects or Cargo builds.
offline_ed2021 = ['rust_std=2021', 'build.rust_std=2021']
offline_proc_macro = ['--cfg', 'feature="default"', '--cfg', 'feature="proc-macro"']

offline_unicode = static_library(
  'unicode_ident', 'unicode-ident-1.0.24/src/lib.rs',
  native : true, rust_abi : 'rust', override_options : offline_ed2021,
)
offline_pm2 = static_library(
  'proc_macro2', 'proc-macro2-1.0.107/src/lib.rs',
  native : true, rust_abi : 'rust', override_options : offline_ed2021,
  rust_args : offline_proc_macro + ['--cfg', 'wrap_proc_macro'],
  link_with : offline_unicode,
)
offline_quote = static_library(
  'quote', 'quote-1.0.47/src/lib.rs',
  native : true, rust_abi : 'rust', override_options : offline_ed2021,
  rust_args : offline_proc_macro,
  link_with : offline_pm2,
)
offline_syn_args = []
foreach feature : ['default', 'derive', 'parsing', 'printing', 'clone-impls', 'proc-macro', 'full', 'visit-mut']
  offline_syn_args += ['--cfg', 'feature="' + feature + '"']
endforeach
offline_syn = static_library(
  'syn', 'syn-2.0.119/src/lib.rs',
  native : true, rust_abi : 'rust', override_options : offline_ed2021,
  rust_args : offline_syn_args,
  link_with : [offline_quote, offline_pm2, offline_unicode],
)
offline_paste = rust.proc_macro(
  'paste', 'paste-1.0.15/src/lib.rs',
  override_options : ['rust_std=2018', 'build.rust_std=2018'],
)
offline_hash = static_library(
  'rustc_hash', 'rustc-hash-2.1.3/src/lib.rs',
  rust_abi : 'rust', override_options : offline_ed2021,
  rust_args : ['--cfg', 'feature="std"'],
)

# compiler_proc is native even though Mesa's dependency lookup is not.
meson.override_dependency('syn', declare_dependency(
  version : '2.0.119', link_with : [offline_syn, offline_pm2, offline_quote],
))
meson.override_dependency('paste', declare_dependency(version : '1.0.15', link_with : offline_paste))
meson.override_dependency('rustc-hash', declare_dependency(version : '2.1.3', link_with : offline_hash))
