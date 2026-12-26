# cmake -DFROM=<folder> -DTO=<folder> -P StageFolder.cmake
# Copies the contents of FROM into TO. Executables that share an output folder run this at the same time, so it takes a lock. Files that
# are already there with the same time are left alone, so a running program that has one loaded is no obstacle.
get_filename_component(_parent "${TO}" DIRECTORY)
file(LOCK "${_parent}/.stage.lock" GUARD PROCESS TIMEOUT 120)
file(COPY "${FROM}/" DESTINATION "${TO}")
