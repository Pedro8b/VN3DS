# rpy2vnds: converts a Ren'Py game into a VNDS novel on the PC (same code as the 3DS importer).
SRC := ../../source/core
CORE := $(SRC)/util.cpp $(SRC)/vfs.cpp $(SRC)/renpy_pickle.cpp $(SRC)/renpy_archive.cpp $(SRC)/renpy_convert.cpp $(SRC)/renpy_rpy.cpp
OBJ := $(patsubst $(SRC)/%.cpp,obj/%.o,$(CORE)) obj/main.o
CXXFLAGS := -O2 -g -std=gnu++17 -Wall -Wno-unused-function -fno-exceptions -fno-rtti
rpy2vnds: $(OBJ)
	g++ -o $@ $^ -lz
obj/%.o: $(SRC)/%.cpp $(wildcard $(SRC)/*.h)
	@mkdir -p obj; g++ $(CXXFLAGS) -c $< -o $@
obj/main.o: main.cpp $(wildcard $(SRC)/*.h)
	@mkdir -p obj; g++ $(CXXFLAGS) -c $< -o $@
clean:
	rm -rf obj rpy2vnds
