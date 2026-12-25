# rpy2vnds: converts a Ren'Py game into a VNDS novel on the PC (same code as the 3DS importer).
SRC := ../../source/core
CORE := $(SRC)/util.cpp $(SRC)/vfs.cpp $(SRC)/image.cpp $(SRC)/renpy_pickle.cpp $(SRC)/renpy_archive.cpp $(SRC)/renpy_convert.cpp $(SRC)/renpy_rpy.cpp \
        $(SRC)/webm.cpp $(SRC)/video_transcode.cpp
WEBP := $(wildcard $(SRC)/../third_party/libwebp/src/*/*.c)
VPXD := $(SRC)/../third_party/libvpx
VPX := $(shell find $(VPXD) -name '*.c')
OBJ := $(patsubst $(SRC)/%.cpp,obj/%.o,$(CORE)) $(patsubst $(SRC)/../third_party/libwebp/src/%.c,obj/webp/%.o,$(WEBP)) $(patsubst $(VPXD)/%.c,obj/vpx/%.o,$(VPX)) obj/main.o
CXXFLAGS := -O2 -g -std=gnu++17 -I/usr/include/opus -Wall -Wno-unused-function -fno-exceptions -fno-rtti
rpy2vnds: $(OBJ)
	g++ -o $@ $^ -lopus -lvorbisidec -logg -lz -lpthread
obj/%.o: $(SRC)/%.cpp $(wildcard $(SRC)/*.h)
	@mkdir -p obj; g++ $(CXXFLAGS) -c $< -o $@
obj/webp/%.o: $(SRC)/../third_party/libwebp/src/%.c
	@mkdir -p $(dir $@); gcc -O2 -w -I$(SRC)/../third_party/libwebp -c $< -o $@
obj/vpx/%.o: $(VPXD)/%.c
	@mkdir -p $(dir $@); gcc -O2 -w -I$(VPXD) -c $< -o $@
obj/main.o: main.cpp $(wildcard $(SRC)/*.h)
	@mkdir -p obj; g++ $(CXXFLAGS) -c $< -o $@
clean:
	rm -rf obj rpy2vnds
