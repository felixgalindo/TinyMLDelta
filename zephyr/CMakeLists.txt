# TinyMLDelta Zephyr module: the core, the Zephyr port, and the Kconfig
# options as the macros of runtime/include/tinymldelta_config.h.
#
# License: Apache-2.0

if(CONFIG_TINYMLDELTA)
  set(TMD_ROOT ${CMAKE_CURRENT_LIST_DIR}/..)

  zephyr_include_directories(${TMD_ROOT}/runtime/include include)

  zephyr_library()
  zephyr_library_sources(${TMD_ROOT}/runtime/src/tinymldelta_core.c)
  zephyr_library_sources_ifdef(CONFIG_TINYMLDELTA_PORT src/tmd_port_zephyr.c)

  # tmd_bool(<macro> <option>): <macro> is 1 when the option is set, else 0.
  function(tmd_bool macro option)
    if(${option})
      zephyr_compile_definitions(${macro}=1)
    else()
      zephyr_compile_definitions(${macro}=0)
    endif()
  endfunction()

  # For the whole build, not just this library: tmd_ports_t and the config
  # checks depend on these, so the application must see the same values.
  tmd_bool(TMD_FEAT_COPYADD CONFIG_TINYMLDELTA_COPYADD)
  tmd_bool(TMD_FEAT_RLE CONFIG_TINYMLDELTA_RLE)
  tmd_bool(TMD_FEAT_LZ4TINY CONFIG_TINYMLDELTA_LZ4)
  tmd_bool(TMD_FEAT_LEGACY_CHUNKS CONFIG_TINYMLDELTA_LEGACY_CHUNKS)
  tmd_bool(TMD_FEAT_VERIFY_BASE CONFIG_TINYMLDELTA_VERIFY_BASE)
  tmd_bool(TMD_FEAT_VERIFY_SIG CONFIG_TINYMLDELTA_VERIFY_SIG)
  tmd_bool(TMD_FEAT_OPSET_LIST CONFIG_TINYMLDELTA_OPSET_LIST)
  tmd_bool(TMD_FEAT_LOG CONFIG_TINYMLDELTA_LOG)
  tmd_bool(TMD_ENFORCE_IO_HASH CONFIG_TINYMLDELTA_ENFORCE_IO_HASH)
  zephyr_compile_definitions(
    TMD_SCRATCH_SZ=${CONFIG_TINYMLDELTA_SCRATCH_SIZE}
    TMD_READ_SZ=${CONFIG_TINYMLDELTA_READ_SIZE}
    TMD_REQUIRE_META=${CONFIG_TINYMLDELTA_REQUIRE_META}u
    TMD_FIRMWARE_ARENA_BYTES=${CONFIG_TINYMLDELTA_FIRMWARE_ARENA_BYTES}
    TMD_FIRMWARE_TFLM_ABI=${CONFIG_TINYMLDELTA_FIRMWARE_TFLM_ABI}
    TMD_FIRMWARE_OPSET_HASH=${CONFIG_TINYMLDELTA_FIRMWARE_OPSET_HASH}u
  )
  if(CONFIG_TINYMLDELTA_LZ4)
    zephyr_compile_definitions(TMD_LZ4_WINDOW=${CONFIG_TINYMLDELTA_LZ4_WINDOW})
  endif()
  if(CONFIG_TINYMLDELTA_ENFORCE_IO_HASH)
    zephyr_compile_definitions(TMD_FIRMWARE_IO_HASH=${CONFIG_TINYMLDELTA_FIRMWARE_IO_HASH}u)
  endif()

  # Not mapped, left at their defaults in tinymldelta_config.h:
  #   TMD_NO_CHECK, TMD_USE_CRC32, TMD_USE_CMAC_CRC, TMD_USE_SHA256,
  #   TMD_USE_COSE_SIG: the core checks CRC-32 digests only (TMD_USE_CRC32);
  #   TMD_FEAT_CRC32, TMD_FEAT_AES_CMAC, TMD_FEAT_SHA256: follow from that
  #   choice;
  #   TMD_FEAT_JOURNAL: hooks the core does not call;
  #   TMD_SECTOR_SZ: the core does not use it; the port reads the erase size
  #   from the flash driver.
  # tests/python/test_zephyr_module.py checks that every option is in one of
  # the two lists.
endif()
