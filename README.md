Bluetooth LE application for Linux to read glucose measurements from sensors / meters supporting the Bluetooth Glucose Profile (https://www.bluetooth.com/specifications/specs/glp-1-0-1/).

Application reads from meter and stores measurements to file.

Written in C++20, using dbus-cxx 2 (https://github.com/dbus-cxx/dbus-cxx).  
Communicates with Bluez / bluetoothd over DBus.

Built with CMake (>= 3.22).  
Depends on libsigc++-3.0.

Tested on:
- Ascensia Contour Next
- Roche Accu-Chek Guide Me

Measurements are stored to file with name format:
[device name]\_[date]\_[time].[csv|json]


Build dependencies:


1. cmake (>= 3.22)

Debian:  
sudo apt install cmake


2. c++ compiler (g++-14)

Debian:  
sudo apt install build-essential


3. pkgconf

Debian:  
sudo apt install pkgconf


4. sigc++-3.0

Debian:  
sudo apt install libsigc++-3.0-dev



Build:

1. cmake -S . -B build2.

2. cmake --build build


