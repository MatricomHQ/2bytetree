# Makefile for the FractalTree benchmark

# Compiler and flags
CXX = g++
CXXFLAGS = -std=c++17 -O2 -Wall

# Target executable name
TARGET = benchmark

# Source file
SRC = benchmark.cpp

.PHONY: all clean bench

all: $(TARGET)

$(TARGET): $(SRC)
	$(CXX) $(CXXFLAGS) -o $(TARGET) $(SRC)

bench: all
	./$(TARGET)

clean:
	rm -f $(TARGET) *.mmap
