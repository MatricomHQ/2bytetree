CXX = g++
CXXFLAGS = -O3 -std=c++17 -Wall -Wextra
LDFLAGS =
TARGET = fractal_tree_benchmark
SRC = fractal_tree_benchmark.cpp
MMAP_FILES = $(wildcard *.mmap)

.PHONY: all bench clean

all: $(TARGET)

$(TARGET): $(SRC) fractal_tree_common.h
	$(CXX) $(CXXFLAGS) -o $(TARGET) $(SRC) $(LDFLAGS)

bench: $(TARGET)
	./$(TARGET)

clean:
	rm -f $(TARGET) *.mmap
