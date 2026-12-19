idf_component_register(
    SRCS "app_main.cpp"
    INCLUDE_DIRS "."
    REQUIRES role_patient role_relay role_stress role_hub_radio
)

# Role is fixed per build directory (stored in that directory's CMakeCache), so the
# builds can live side by side without editing app_main.cpp:
#   Patient: idf.py -p COMx flash monitor                                    (build/)
#   Relay:   idf.py -B build_relay -DCC_ROLE_RELAY=1 -p COMy flash monitor   (build_relay/)
#   Stress:  idf.py -B build_stress -DCC_ROLE_STRESS=1 -p COMz flash monitor (build_stress/)
#   Hub:     idf.py -B build_hub -DCC_ROLE_HUB=1 -p COMh flash monitor       (build_hub/, board on the Pi)
if(CC_ROLE_RELAY)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE CARECONNECT_ROLE_IS_RELAY=1)
    message(STATUS "CareConnect role: FLOOR RELAY")
elseif(CC_ROLE_HUB)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE CARECONNECT_ROLE_IS_HUB_RADIO=1)
    message(STATUS "CareConnect role: HUB RADIO")
elseif(CC_ROLE_STRESS)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE CARECONNECT_ROLE_IS_STRESS=1)
    message(STATUS "CareConnect role: STRESS TEST")
else()
    message(STATUS "CareConnect role: PATIENT")
endif()
