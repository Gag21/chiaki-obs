cmake_minimum_required(VERSION 3.16)

find_package(libobs REQUIRED)

add_library(chiaki-obs MODULE
	src/chiaki-obs.c
)

target_link_libraries(chiaki-obs PRIVATE
	OBS::libobs
	chiaki-lib
)

if(TARGET FFMPEG::avutil)
	target_link_libraries(chiaki-obs PRIVATE FFMPEG::avutil)
elseif(FFMPEG_LIBRARIES)
	target_link_libraries(chiaki-obs PRIVATE ${FFMPEG_LIBRARIES})
endif()

if(FFMPEG_INCLUDE_DIRS)
	target_include_directories(chiaki-obs PRIVATE ${FFMPEG_INCLUDE_DIRS})
endif()

set_target_properties(chiaki-obs PROPERTIES
	PREFIX ""
	C_STANDARD 11
)

if(WIN32)
	set_target_properties(chiaki-obs PROPERTIES
		SUFFIX ".dll"
	)
	if(MINGW)
		target_link_options(chiaki-obs PRIVATE -static-libgcc)
	endif()
endif()

install(TARGETS chiaki-obs
	LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}/obs-plugins"
	RUNTIME DESTINATION "obs-plugins/64bit"
)

install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/data/"
	DESTINATION "data/obs-plugins/chiaki-obs"
)
