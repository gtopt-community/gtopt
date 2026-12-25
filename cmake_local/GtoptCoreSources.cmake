#[=======================================================================[.rst:
GtoptCoreSources
----------------

The sources of ``gtopt_core`` (``libgtopt_core``): the infrastructure that
gtopt (LP / SDDP, ``libgtopt``) and gtopt-stability both link, in the
``gtopt`` namespace, with no dependency on the LP layer.

The list is explicit: a file joins the core only when its whole symbol
closure is core too.  ``test/core_link/core_link_check.cpp`` links ONLY
``gtopt::gtopt_core`` (ctest ``gtopt_core.link_check``), so a core file
that reaches into libgtopt fails the build there, never silently.

Phase 1 (2026-12): JSON canonical form + merge_by_uid, PluginLoader and
its integrity / sealed / closed-by-default steps, ResourcePool (header),
the AC power flow, the sparse LU layer, read-side text I/O.

Phase 2: ac_network (network rows + network fingerprint, with
arrow_types / input_traits / builtin_defaults / config_file), the
validation framework (+ the CPU / memory / GPU monitors and the
ResourceGovernor), and the writers: file_io, staged_output (the staging
half of confidential_mode; the sealing policy is a hook,
`OutputSealHook`), output_hash_registry (the streaming half of
output_cert), csv_table_writer, output_write_status.
#]=======================================================================]

include_guard(GLOBAL)

set(GTOPT_CORE_SOURCE_NAMES
    ac_network
    ac_power_flow
    arrow_types
    atomic_file
    attestation
    build_info
    builtin_defaults
    closed_runtime
    compressed_text_file
    config_file
    cpu_monitor
    csv_reader
    csv_table_writer
    csv_writer
    file_io
    gpu_monitor
    hardware_info
    input_traits
    install_manifest
    json_canonical
    json_strict
    json_write
    log_async
    log_flush
    memory_monitor
    merge_by_uid
    oracle_plugin
    minisign
    output_hash_registry
    output_write_status
    path_sandbox
    platform/dynlib
    platform/file_ops
    platform/file_security
    platform/posix_io
    platform/process
    platform/spawn
    plugin_integrity
    plugin_loader
    process_util
    resource_governor
    run_control
    sealed_loader
    sealed_mode
    secure_file
    security_checks
    sha256
    signal_manager
    sparse_lu
    sparse_lu_dump
    staged_output
    table
    temp_registry
    trusted_key_file
    utf8
    validation_framework
    work_pool
)

set(GTOPT_CORE_SOURCES)
foreach(_name IN LISTS GTOPT_CORE_SOURCE_NAMES)
  list(APPEND GTOPT_CORE_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/source/${_name}.cpp")
endforeach()
unset(_name)
