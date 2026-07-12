# CMake generated Testfile for 
# Source directory: C:/Users/Acer/OneDrive/Desktop/order-book-simulator
# Build directory: C:/Users/Acer/OneDrive/Desktop/order-book-simulator/build-asan
# 
# This file includes the relevant testing commands required for 
# testing this directory and lists subdirectories to be tested as well.
add_test(correctness "C:/Users/Acer/OneDrive/Desktop/order-book-simulator/build-asan/correctness_test.exe")
set_tests_properties(correctness PROPERTIES  _BACKTRACE_TRIPLES "C:/Users/Acer/OneDrive/Desktop/order-book-simulator/CMakeLists.txt;77;add_test;C:/Users/Acer/OneDrive/Desktop/order-book-simulator/CMakeLists.txt;0;")
add_test(concurrent "C:/Users/Acer/OneDrive/Desktop/order-book-simulator/build-asan/concurrent_stress_test.exe")
set_tests_properties(concurrent PROPERTIES  _BACKTRACE_TRIPLES "C:/Users/Acer/OneDrive/Desktop/order-book-simulator/CMakeLists.txt;78;add_test;C:/Users/Acer/OneDrive/Desktop/order-book-simulator/CMakeLists.txt;0;")
