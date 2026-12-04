# Build MySQL from source
```bash
> git clone https://github.com/mysql/mysql-server.git 
> cd mysql-server 
> git checkout 6846e6b2f72931991cc9fd589dc9946ea2ab58c9 
```
In `CMakeList.txt`, at line 580, please add:
```bash
STRING_APPEND(CMAKE_C_FLAGS  " -fno-jump-tables")
STRING_APPEND(CMAKE_CXX_FLAGS " -fno-jump-tables")
STRING_APPEND(CMAKE_C_FLAGS " -no-pie")
STRING_APPEND(CMAKE_CXX_FLAGS " -no-pie")
```
Also, in `CMakeList.txt`, turn off `ld.gold` linker: \
change `OPTION(USE_LD_GOLD "Use GNU gold linker" ON)` to be `OPTION(USE_LD_GOLD "Use GNU gold linker" OFF)`

Then build `mysqld` from source:
```bash
> export CC=gcc 
> export CXX=g++
> mkdir build && cd build 
> cmake .. -DWITH_BOOST={path of the boost_1_73_0 directory} -DCMAKE_CXX_LINK_FLAGS=-Wl,--emit-relocs -DCMAKE_C_LINK_FLAGS=-Wl,--emit-relocs -DBUILD_CONFIG=mysql_release 
> make -j
> make install
```
To initialize MySQL, run:
```bash
> chown -R {user} {path to MySQL directory}
> {path to MySQL directory}/bin/mysqld --initialize-insecure --user=root --datadir={your data dir path of MySQL} 
> {path to MySQL directory}/bin/mysqld --user=root --port=3306 --datadir={your data dir path of MySQL}
```
In another terminal, run:
```bash
> mysql -u root
> CREATE USER 'xobo'@'localhost';
> GRANT ALL PRIVILEGES ON *.* TO 'xobo'@'localhost' WITH GRANT OPTION;
> CREATE DATABASE xobo_db;
> QUIT;
> mysqladmin -u root shutdown
```
_Note_: 
1. {path to MySQL directory} is normally `/usr/local/mysql` unless otherwise specified during MySQL server's installation.  
2. {user} should be your linux user name. 