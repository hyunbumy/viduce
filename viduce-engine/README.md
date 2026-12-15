# Viduce Engine

All commands below must be run **inside the development container**. Start it
from the repo root with `./dev.sh`, which builds and starts the `viduce-dev`
container with this repo mounted at `/usr/src/viduce`, then open a shell with
`./dev.sh exec dev bash`. Then
`cd /usr/src/viduce/engine` before running any of the commands in this
document.

## Running the demo
* Build all targets
```
cmake -B build
cmake --build build -j 18
```

* Run the demo
```
VIDUCE_UPSCALER_PATH=<path_to_model> ./build/src/demo <input_file_path> <output_dir>
```

## Running tests
* Build all targets as specified above
* Run the tests
```
cd build
ctests
```

### Running tests under ThreadSanitizer
Tests that exercise concurrency are labelled `tsan`. Build them with TSan in a
separate build directory and run only those:
```
cmake -B build-tsan -DVIDUCE_SANITIZER=thread
cmake --build build-tsan --target tsan_tests -j 18
cd build-tsan
ctest -L tsan
```
