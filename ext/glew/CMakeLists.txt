if(NOT APPLE OR USE_SYSTEM_FFMPEG)
  find_package(GLEW)
endif()
if((NOT APPLE OR USE_SYSTEM_FFMPEG) AND GLEW_FOUND AND NOT USE_LIBNX)
    add_library(system_glew INTERFACE)
    add_library(Ext::GLEW ALIAS system_glew)
    target_link_libraries(system_glew INTERFACE GLEW::GLEW)
else()
    if(APPLE)
      # By name: FindOpenGL's framework path adds -F for the SDK CMake found, which can differ
      # from the compiler's default SDK and mix the two SDKs' headers.
      set(GLEW_GL_LIBRARIES "-framework OpenGL")
    else()
      find_package(OpenGL REQUIRED)
      set(GLEW_GL_LIBRARIES ${OPENGL_LIBRARIES})
      set(GLEW_GL_INCLUDE_DIR ${OPENGL_INCLUDE_DIR})
    endif()
    add_library(glew STATIC
      GL/glew.h
      GL/glxew.h
      GL/wglew.h
      glew.c
    )
    add_library(Ext::GLEW ALIAS glew)
    target_link_libraries(glew PUBLIC ${GLEW_GL_LIBRARIES})
    target_compile_definitions(glew PUBLIC GLEW_NO_GLU GLEW_STATIC)
    if(USE_LIBNX)
      target_compile_definitions(glew PUBLIC GLEW_EGL)
    endif()
    target_include_directories(glew PUBLIC . ${GLEW_GL_INCLUDE_DIR})
    set_target_properties(glew PROPERTIES
      EXCLUDE_FROM_ALL ON
    )
endif()
