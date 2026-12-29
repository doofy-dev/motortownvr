if(NOT EXISTS "${destination}/MotorTownVR.ini")
    configure_file("${CMAKE_CURRENT_LIST_DIR}/../MotorTownVR.ini" "${destination}/MotorTownVR.ini" COPYONLY)
endif()
