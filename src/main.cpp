#include "commands.hpp"
#include "container.hpp"

#include <cstring>
#include <iostream>

static void usage() {
    std::cerr <<
        "Docksmith — a simplified Docker-like build and runtime system\n"
        "\n"
        "IMPORTANT: Requires Linux (run inside a Linux VM on macOS/Windows).\n"
        "\n"
        "Usage:\n"
        "  docksmith build -t <name:tag> [--no-cache] <context>\n"
        "  docksmith images\n"
        "  docksmith rmi   <name:tag>\n"
        "  docksmith run   [-e KEY=VALUE]... <name:tag> [cmd...]\n"
        "  docksmith import <name:tag> <tarfile>\n"
        "\n"
        "Commands:\n"
        "  build   Build an image from a Docksmithfile\n"
        "  images  List all images in the local store\n"
        "  rmi     Remove an image manifest and its layer files\n"
        "  run     Run a container from an image\n"
        "  import  Import a base image from a tar or tar.gz archive\n";
}

int main(int argc, char** argv) {
    if (argc < 2) { usage(); return 1; }

    const char* cmd = argv[1];

    try {
        if      (strcmp(cmd, "build")  == 0) cmd_build (argc - 2, argv + 2);
        else if (strcmp(cmd, "images") == 0) cmd_images(argc - 2, argv + 2);
        else if (strcmp(cmd, "rmi")    == 0) cmd_rmi   (argc - 2, argv + 2);
        else if (strcmp(cmd, "run")    == 0) cmd_run   (argc - 2, argv + 2);
        else if (strcmp(cmd, "import") == 0) cmd_import(argc - 2, argv + 2);
        else {
            std::cerr << "docksmith: unknown command \"" << cmd << "\"\n\n";
            usage();
            return 1;
        }
    } catch (const std::exception& e) {
        std::cerr << "docksmith: error: " << e.what() << "\n";
        return 1;
    }
    return 0;
}
