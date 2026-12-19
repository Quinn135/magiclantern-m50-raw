# mlvcrx: EOS M50 lossless (CRX) MLV -> uncompressed MLV.  `make`, then ./mlvcrx or ./convert_all.sh
CXX ?= g++
CC ?= gcc
CXXFLAGS ?= -O3 -march=native -std=c++17 -pthread
CFLAGS ?= -O3 -march=native -std=gnu99
CRX_M50 = ../../../modules/raw_video/mlv_play/crx_m50.c

mlvcrx: mlvcrx.cpp crx_libraw.cpp crx_shim.h $(CRX_M50)
	$(CC) $(CFLAGS) -c -o crx_m50.o $(CRX_M50)
	$(CXX) $(CXXFLAGS) -o $@ mlvcrx.cpp crx_m50.o
	rm -f crx_m50.o

clean:
	rm -f mlvcrx crx_m50.o

# make test CLIP=/path/to/lossless.MLV : camera decoder == LibRaw on every frame, then fuzz it
test: tests/crx_compare.cpp tests/crx_fuzz.c $(CRX_M50)
	@test -n "$(CLIP)" || (echo "usage: make test CLIP=/path/to/M50/lossless.MLV"; exit 1)
	$(CC) $(CFLAGS) -c -o crx_m50.o $(CRX_M50)
	$(CXX) $(CXXFLAGS) -w -I../../../modules/raw_video/mlv_play -o tests/crx_compare tests/crx_compare.cpp crx_m50.o
	$(CC) -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -std=gnu99 -I../../../modules/raw_video/mlv_play -o tests/crx_fuzz tests/crx_fuzz.c $(CRX_M50)
	rm -f crx_m50.o
	./tests/crx_compare "$(CLIP)"
	ASAN_OPTIONS=detect_leaks=0 ./tests/crx_fuzz "$(CLIP)" 2000
	./tests/cli_test.sh "$(CLIP)"
