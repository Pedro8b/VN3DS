# rpy2vnds: converts a Ren'Py game into a VNDS novel on the PC (same code as the 3DS importer).
SRC := ../../source/core
CORE := $(SRC)/util.cpp $(SRC)/vfs.cpp $(SRC)/image.cpp $(SRC)/renpy_pickle.cpp $(SRC)/renpy_archive.cpp $(SRC)/renpy_convert.cpp $(SRC)/renpy_rpy.cpp
WEBP := $(wildcard $(SRC)/../third_party/libwebp/src/*/*.c)
OBJ := $(patsubst $(SRC)/%.cpp,obj/%.o,$(CORE)) $(patsubst $(SRC)/../third_party/libwebp/src/%.c,obj/webp/%.o,$(WEBP)) obj/main.o
CXXFLAGS := -O2 -g -std=gnu++17 -Wall -Wno-unused-function -fno-exceptions -fno-rtti
rpy2vnds: $(OBJ)
	g++ -o $@ $^ -lz
obj/%.o: $(SRC)/%.cpp $(wildcard $(SRC)/*.h)
	@mkdir -p obj; g++ $(CXXFLAGS) -c $< -o $@
obj/webp/%.o: $(SRC)/../third_party/libwebp/src/%.c
	@mkdir -p $(dir $@); gcc -O2 -w -I$(SRC)/../third_party/libwebp -c $< -o $@
obj/main.o: main.cpp $(wildcard $(SRC)/*.h)
	@mkdir -p obj; g++ $(CXXFLAGS) -c $< -o $@
clean:
	rm -rf obj rpy2vnds
