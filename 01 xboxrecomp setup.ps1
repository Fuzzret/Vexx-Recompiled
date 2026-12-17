git clone https://github.com/sp00nznet/xboxrecomp.git
cp -r xboxrecomp/templates/new-game Vexx_Recompiled
cd Vexx_Recompiled
git init
cmake -S ../xboxrecomp -B ../xboxrecomp/build
cmake --build ../xboxrecomp/build --config Release