g++ -o camera-server -O3 camera-server.cpp $(pkg-config --cflags opencv4) $(pkg-config --libs opencv4)

