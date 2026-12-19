# flywheel --jar: the runtime of jars (runtime/java) is compiled with javac and embedded into the
# compiler. Without a JDK, Flywheel builds as usual and --jar says what is missing.
option(FLYWHEEL_JAR "Embed the Java runtime that flywheel --jar needs, when a JDK is found" ON)
set(FW_JAVAC "")
if(FLYWHEEL_JAR)
  find_program(FW_JAVAC_PROGRAM javac HINTS "$ENV{JAVA_HOME}/bin")
  if(FW_JAVAC_PROGRAM)
    execute_process(COMMAND "${FW_JAVAC_PROGRAM}" -version OUTPUT_VARIABLE FW_JAVAC_VERSION ERROR_VARIABLE FW_JAVAC_VERSION)
    string(REGEX MATCH "[0-9]+" FW_JAVAC_MAJOR "${FW_JAVAC_VERSION}")
    if(FW_JAVAC_MAJOR AND FW_JAVAC_MAJOR GREATER_EQUAL 17)
      set(FW_JAVAC "${FW_JAVAC_PROGRAM}")
    endif()
  endif()
  if(FW_JAVAC)
    message(STATUS "flywheel --jar: compiling its runtime with ${FW_JAVAC}")
  else()
    message(STATUS "flywheel --jar: off, as no JDK 17 or newer was found")
  endif()
endif()
file(GLOB FW_JAVA_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/runtime/java/flywheel/runtime/*.java")
add_custom_command(
  OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/java_runtime.cpp"
  COMMAND ${CMAKE_COMMAND} "-DJAVAC=${FW_JAVAC}" "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/runtime/java/flywheel/runtime"
          "-DCLASS_DIR=${CMAKE_CURRENT_BINARY_DIR}/java_runtime"
          "-DOUTPUT=${CMAKE_CURRENT_BINARY_DIR}/java_runtime.cpp"
          -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/EmbedJava.cmake"
  DEPENDS ${FW_JAVA_SOURCES} "${CMAKE_CURRENT_SOURCE_DIR}/cmake/EmbedJava.cmake"
  COMMENT "Compiling and embedding the Java runtime of flywheel --jar")
