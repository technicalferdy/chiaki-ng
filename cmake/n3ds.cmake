# Toolchain file for the New Nintendo 3DS port (devkitARM + libctru).
set(DEVKITPRO "$ENV{DEVKITPRO}" CACHE PATH "Path to devkitPro")
if(NOT DEVKITPRO)
	message(FATAL_ERROR "Please set DEVKITPRO env before calling cmake. https://devkitpro.org/wiki/Getting_Started")
endif()

include("${DEVKITPRO}/cmake/3DS.cmake")
set(PORTLIBS "${DEVKITPRO}/portlibs/3ds" CACHE PATH "Path to devkitPro 3DS portlibs")

set(N3DS TRUE)
