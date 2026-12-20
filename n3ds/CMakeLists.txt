# New Nintendo 3DS frontend for chiaki-ng.

add_executable(chiaki-n3ds
	src/main.c
	src/config.c
	src/video.c
	src/audio.c
	src/stream.c
	src/panel.c)

target_link_libraries(chiaki-n3ds chiaki-lib citro2d citro3d)

ctr_generate_smdh(chiaki-ng.smdh
	NAME "chiaki-ng"
	DESCRIPTION "PlayStation Remote Play"
	AUTHOR "chiaki-ng contributors")

ctr_create_3dsx(chiaki-n3ds
	OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/chiaki-ng.3dsx"
	SMDH "${CMAKE_CURRENT_BINARY_DIR}/chiaki-ng.smdh")

# chiaki's unit tests as a separate 3DS app (chiaki-unit.3dsx)
option(CHIAKI_N3DS_UNIT_TESTS "Build chiaki's unit tests as a 3DS app" OFF)
if(CHIAKI_N3DS_UNIT_TESTS)
	set(TEST_DIR "${CMAKE_SOURCE_DIR}/test")
	add_library(munit-n3ds STATIC "${TEST_DIR}/munit/munit.c")
	target_include_directories(munit-n3ds PUBLIC "${TEST_DIR}/munit")
	target_compile_definitions(munit-n3ds PUBLIC MUNIT_NO_FORK MUNIT_NO_BUFFER)

	add_executable(chiaki-n3ds-unit
		test/unit_main.c
		"${TEST_DIR}/main.c"
		"${TEST_DIR}/rpcrypt.c"
		"${TEST_DIR}/gkcrypt.c"
		"${TEST_DIR}/seqnum.c"
		"${TEST_DIR}/keystate.c"
		"${TEST_DIR}/feedback.c"
		"${TEST_DIR}/reorderqueue.c"
		"${TEST_DIR}/fec.c"
		"${TEST_DIR}/test_log.c"
		"${TEST_DIR}/bitstream.c"
		"${TEST_DIR}/regist.c")
	set_source_files_properties("${TEST_DIR}/main.c" PROPERTIES COMPILE_DEFINITIONS "main=chiaki_unit_main")
	target_link_libraries(chiaki-n3ds-unit chiaki-lib munit-n3ds)

	ctr_create_3dsx(chiaki-n3ds-unit
		OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/chiaki-unit.3dsx")
endif()
