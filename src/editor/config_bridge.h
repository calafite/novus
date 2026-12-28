/*
 * author: Walter Linhares
 * created: 2026-12-27
 * modified: 2026-12-27
 */
#pragma once

#include "config/config_port.h"
#include "editor/workspace.h"

/**
 * build the concrete Workspace adapter implementing ConfigPort.
 */
[[nodiscard]] ConfigPort config_bridge_port(Workspace* workspace);

/**
 * build a read-only ConfigPort adapter backed by a const Workspace pointer.
 */
[[nodiscard]] ConfigPort config_bridge_port_const(const Workspace* workspace);
