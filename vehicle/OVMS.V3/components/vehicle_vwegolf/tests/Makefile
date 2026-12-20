CXX      := g++
CXXFLAGS := -std=c++17 -Wall -Wextra -g \
            -DVWEGOLF_NATIVE_TEST \
            -Imock \
            -I. \
            -I../src \
            -include mock/mock_ovms.hpp

SRC := mock/mock_ovms.cpp \
       ../src/vehicle_vwegolf.cpp \
       ../src/vehicle_vwegolf_bat_ctrl.cpp \
       ../src/vehicle_vwegolf_obd.cpp \
       ../src/bap/bap.cpp \
       ../src/egolf/battery_control.cpp \
       ../src/egolf/variant.cpp \
       ../src/egolf/bms.cpp \
       ../src/egolf/charger.cpp \
       ../src/egolf/ident.cpp \
       test_can_decode.cpp \
       test_crtd_replay.cpp \
       test_bap.cpp \
       test_bat_ctrl.cpp \
       test_wake.cpp \
       test_obd.cpp \
       test_variant.cpp \
       test_health.cpp \
       test_read.cpp \
       test_charge.cpp \
       test_cells.cpp \
       test_history.cpp \
       test_ident.cpp

all: test

test: $(SRC)
	$(CXX) $(CXXFLAGS) $^ -o $@
	./$@

clean:
	rm -f test

.PHONY: all test clean
