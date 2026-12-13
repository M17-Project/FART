# fartctl: command line client of the fartd control socket. It compiles
# the command and field tables of fartd (src/daemon/*.def) for its help.
add_executable(fartctl main.c)
target_include_directories(fartctl PRIVATE ${PROJECT_SOURCE_DIR}/src/daemon)
