include_directories(${mosquitto_SOURCE_DIR} ${mosquitto_SOURCE_DIR}/include
			${OPENSSL_INCLUDE_DIR} ${STDBOOL_H_PATH} ${STDINT_H_PATH})

add_library(mosquitto_json_validation MODULE mosquitto_json_validation.cpp)
set_target_properties(mosquitto_json_validation PROPERTIES
	POSITION_INDEPENDENT_CODE 1
	CXX_STANDARD 20
)
set_target_properties(mosquitto_json_validation PROPERTIES PREFIX "")

find_package(Blaze REQUIRED COMPONENTS evaluator compiler)
target_link_libraries(mosquitto_json_validation PUBLIC
	sourcemeta::blaze::evaluator
	sourcemeta::blaze::compiler
)

install(TARGETS mosquitto_json_validation RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}" LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}")
