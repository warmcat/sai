#
# sai-virt runs its VMs with libvirt on Linux, and on macOS with Apple's
# Virtualization.framework, through the sai-vz helper, see v-vz.c
#

set(SUB "sai-virt")
set(VIRT_BACKEND_SRCS)
set(VIRT_BACKEND_LIBS)

if (APPLE)
	set(VIRT_BACKEND_SRCS v-vz.c)
	set(VIRT_OK 1)
else()
	find_library(VIRT_LIB_PATH NAMES "virt")
	if (VIRT_LIB_PATH)
		set(VIRT_BACKEND_SRCS v-libvirt.c)
		set(VIRT_BACKEND_LIBS ${VIRT_LIB_PATH})
		set(VIRT_OK 1)
	endif()
endif()

if (VIRT_OK)

	set(CPACK_DEBIAN_VIRT_PACKAGE_NAME "sai-virt")

	set(SRCS
		v-sai.c
		v-ws-server.c
		${VIRT_BACKEND_SRCS}
		v-http-api.c
		v-token.c
		v-mem.c
		v-mac.c
		v-conf.c
		../common/c-utils.c
		../common/c-fleetlog.c
		../common/struct-metadata.c
	)

	set(requirements 1)
	require_lws_config(LWS_WITH_CLIENT		1 requirements)
	require_lws_config(LWS_WITH_STRUCT_JSON		1 requirements)
	require_lws_config(LWS_WITH_SECURE_STREAMS	1 requirements)

	if (requirements)
		add_executable(${SUB} ${SRCS})
		add_dependencies(${SUB} sai_git_hash)
		if (APPLE)
			set_property(TARGET ${SUB} PROPERTY MACOSX_RPATH YES)
			# where sai-virt looks for sai-vz unless its conf says
			target_compile_definitions(${SUB} PRIVATE
				SAI_VZ_HELPER="${CMAKE_INSTALL_PREFIX}/${BIN_DIR}/sai-vz")
		endif()

		if (SAI_LWS_INC_PATH)
			target_include_directories(${SUB} PRIVATE ${SAI_LWS_INC_PATH})
		endif()

		if (HAS_LIBCAP)
			find_library(CAP_LIB_PATH NAMES "cap")
		endif()

		target_link_libraries(${SUB} websockets ${SAI_LWS_LIB_PATH} ${VIRT_BACKEND_LIBS} ${LIBWEBSOCKETS_DEP_LIBS})

		message("LWS_OPENSSL_LIBRARIES ${SUB} '${LWS_OPENSSL_LIBRARIES}'")
		if (LWS_OPENSSL_LIBRARIES)
			target_link_libraries(${SUB} ${LWS_OPENSSL_LIBRARIES})
		endif()

		if (SAI_EXT_PTHREAD_LIBRARIES)
			target_link_libraries(${SUB} ${SAI_EXT_PTHREAD_LIBRARIES})
		endif()
		if (HAS_LIBCAP)
			target_link_libraries(${SUB} ${CAP_LIB_PATH})
		endif()

		if (MSVC OR WIN32)
			target_link_libraries(${SUB} ws2_32.lib userenv.lib psapi.lib iphlpapi.lib)
		endif()

		install(TARGETS "sai-virt"
			RUNTIME DESTINATION "${BIN_DIR}" COMPONENT virt)

	endif(requirements)

	if (APPLE)
		#
		# sai-vz, which runs each VM: Objective-C, built as C with
		# clang's -x objective-c, since we can't ask cmake 3.10 for
		# OBJC.  Cocoa's types mix signed and unsigned throughout, so
		# -Wconversion is too noisy to be useful here.
		#
		set_source_files_properties(vz/sai-vz.m PROPERTIES
			LANGUAGE C
			COMPILE_FLAGS "-x objective-c -fobjc-arc -Wno-conversion -Wno-sign-conversion")

		add_executable(sai-vz vz/sai-vz.m)
		target_compile_options(sai-vz PRIVATE -mmacosx-version-min=13.0)
		set_target_properties(sai-vz PROPERTIES
			LINK_FLAGS "-mmacosx-version-min=13.0"
			BUILD_WITH_INSTALL_RPATH TRUE)
		target_link_libraries(sai-vz
			"-framework Foundation"
			"-framework AppKit"
			"-framework Virtualization")

		#
		# The framework only lets a binary with this entitlement run
		# VMs.  An ad-hoc signature carries it, no developer account is
		# needed.  It's signed again once installed, in case installing
		# it changed it.
		#
		set(SAI_VZ_ENT "${CMAKE_CURRENT_SOURCE_DIR}/vz/sai-vz.entitlements")
		add_custom_command(TARGET sai-vz POST_BUILD
			COMMAND codesign --force --sign - --entitlements
				"${SAI_VZ_ENT}" "$<TARGET_FILE:sai-vz>"
			COMMENT "Signing sai-vz with the virtualization entitlement")

		install(TARGETS sai-vz
			RUNTIME DESTINATION "${BIN_DIR}" COMPONENT virt)
		install(CODE "execute_process(COMMAND codesign --force --sign - --entitlements \"${SAI_VZ_ENT}\" \"\$ENV{DESTDIR}${CMAKE_INSTALL_PREFIX}/${BIN_DIR}/sai-vz\")"
			COMPONENT virt)
	endif()

else()
	message("libvirt not found, skipping sai-virt")
endif()

include(CPack)
