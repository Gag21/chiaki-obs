cmake_minimum_required(VERSION 3.16)

find_package(libobs REQUIRED)

add_library(obs-chiaki-ng MODULE
	src/obs-chiaki-ng.c
)

target_link_libraries(obs-chiaki-ng PRIVATE
	OBS::libobs
	chiaki-lib
)

if(TARGET FFMPEG::avutil)
	target_link_libraries(obs-chiaki-ng PRIVATE FFMPEG::avutil)
elseif(FFMPEG_LIBRARIES)
	target_link_libraries(obs-chiaki-ng PRIVATE ${FFMPEG_LIBRARIES})
endif()

if(FFMPEG_INCLUDE_DIRS)
	target_include_directories(obs-chiaki-ng PRIVATE ${FFMPEG_INCLUDE_DIRS})
endif()

set_target_properties(obs-chiaki-ng PROPERTIES
	PREFIX ""
	C_STANDARD 11
)

if(WIN32)
	set_target_properties(obs-chiaki-ng PROPERTIES
		SUFFIX ".dll"
	)
	if(MINGW)
		target_link_options(obs-chiaki-ng PRIVATE -static-libgcc)
	endif()
endif()

install(TARGETS obs-chiaki-ng
	LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}/obs-plugins"
	RUNTIME DESTINATION "obs-plugins/64bit"
)

install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/data/"
	DESTINATION "data/obs-plugins/obs-chiaki-ng"
)
