/*
 * author: Walter Linhares
 * created: 2026-12-27
 * modified: 2026-12-27
 */
#pragma once

#include "editor/workspace.h"
#include "lsp/host_port.h"

/**
 * build the concrete Workspace adapter implementing LspHostPort.
 */
LspHostPort lsp_bridge_port(Workspace* workspace);

/**
 * bind workspace's LspHostPort adapter onto workspace->lsp.
 */
void lsp_bridge_attach(Workspace* workspace);
