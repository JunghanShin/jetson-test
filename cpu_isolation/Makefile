CXXFLAGS := -O2 -std=c++17 -Wall -Wextra -pthread
BINS := trigger stress run_test

all: $(BINS)
%: %.cpp
	$(CXX) $(CXXFLAGS) $< -o $@
clean:
	rm -f $(BINS)
.PHONY: all clean
