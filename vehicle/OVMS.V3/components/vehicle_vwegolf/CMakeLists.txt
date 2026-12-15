set(srcs)
set(include_dirs)

if (CONFIG_OVMS_VEHICLE_VWEGOLF)
  list(APPEND srcs "src/vehicle_vwegolf.cpp" "src/vehicle_vwegolf_bat_ctrl.cpp"
                   "src/vehicle_vwegolf_obd.cpp"
                   "src/bap/bap.cpp" "src/egolf/battery_control.cpp"
                   "src/egolf/variant.cpp" "src/egolf/bms.cpp"
                   "src/egolf/charger.cpp" "src/egolf/ident.cpp")
  list(APPEND include_dirs "src")
endif ()

# requirements can't depend on config
idf_component_register(SRCS ${srcs}
                       INCLUDE_DIRS ${include_dirs}
                       PRIV_REQUIRES "main"
                       WHOLE_ARCHIVE)
