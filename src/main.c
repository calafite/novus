/*
 * author: Walter Linhares
 * created: 2026-09-04
 * modified: 2026-12-28
 */
#include "editor/app.h"

/**
 * delegate process startup and exit code reporting to app_main.
 *
 * @param argument_count process argument count.
 * @param argument_values process argument vector.
 * @return process exit status from app_main.
 */
int main(int argument_count, char** argument_values) {
    return app_main(argument_count, argument_values);
}
