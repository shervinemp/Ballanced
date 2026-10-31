# Console services shared by the Wii player, rasterizer and managers.
add_library(WiiSystem STATIC
        System/LibcCompat.c
        System/WiiAutoplay.cpp
        System/WiiAutoplay.h
        System/WiiPartitions.cpp
        System/WiiPartitions.h
        System/WiiProfiler.cpp
        System/WiiProfiler.h
        System/WiiSystem.cpp
        System/WiiSystem.h
)
target_include_directories(WiiSystem PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/System")
# libogc's standard libraries (ogc, wiiuse, bte) come from the toolchain.
target_link_libraries(WiiSystem PUBLIC fat wiikeyboard)

# NTFS partitions on USB drives (and SD cards), through libntfs-wii, the Wii
# port of NTFS-3G (submodule libntfs). It is GPL-2.0, so a boot.dol built with
# it is covered by the GPL as well; turn this off for a FAT-only build.
option(BALLANCE_WII_NTFS "Read NTFS partitions (links the GPL-2.0 libntfs-wii)" ON)
if (BALLANCE_WII_NTFS)
    set(_ntfs "${CMAKE_CURRENT_SOURCE_DIR}/libntfs")
    if (NOT EXISTS "${_ntfs}/include/ntfs.h")
        message(FATAL_ERROR "Source/WiiPlatform/libntfs is missing: run "
                "\"git submodule update --init Source/WiiPlatform/libntfs\", "
                "or configure with -DBALLANCE_WII_NTFS=OFF.")
    endif ()
    file(GLOB _ntfs_sources CONFIGURE_DEPENDS "${_ntfs}/source/*.c")
    add_library(WiiNtfs STATIC ${_ntfs_sources})
    target_include_directories(WiiNtfs PUBLIC "${_ntfs}/include" PRIVATE "${_ntfs}/source")
    target_compile_definitions(WiiNtfs PRIVATE HAVE_CONFIG_H)
    # The library takes BOOL from libogc, which now keeps it in gcbool.h. Its
    # warnings are NTFS-3G's own.
    target_compile_options(WiiNtfs PRIVATE "SHELL:-include gcbool.h" -w)
    # File handles reach devoptab drivers as void *, no longer as int.
    ballance_wii_patch(libntfs
            ROOT "${_ntfs}"
            PATCH "${BALLANCE_WII_PATCH_DIR}/libntfs/devoptab-fd.patch"
                  "${BALLANCE_WII_PATCH_DIR}/libntfs/mount-diagnostics.patch"
                  "${BALLANCE_WII_PATCH_DIR}/libntfs/ntfsinternal-fixes.patch"
                  "${BALLANCE_WII_PATCH_DIR}/libntfs/ntfsdir-fixes.patch"
            FILES source/ntfsfile.c source/ntfsfile.h source/ntfs.c source/ntfsinternal.c
                  source/ntfsdir.c
            TARGETS WiiNtfs
    )
    target_link_libraries(WiiSystem PRIVATE WiiNtfs)
    target_compile_definitions(WiiSystem PRIVATE BALLANCE_WII_NTFS)
endif ()
