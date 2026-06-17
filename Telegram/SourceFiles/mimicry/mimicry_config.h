/*
This file is part of Mimicry,
a Telegram Desktop modification.

Build mode toggle. Flip kDebugMode before building.
  true  = developer build: extra LOG() output and a "[DEV]" badge in the
          sidebar panel title. Used by gating verbose mid-stream tracing
          (see mimicry_context.cpp / mimicry_sidebar.cpp call sites).
  false = release build: quiet logging, no badge.

Note: the local-first architecture spawns the Python agent server as a child
process; there is no remote server URL to switch between. Networking choices
(prompts/keys/models) are made by mimicry_server/services/cloud_client.py
against MIMICRY_CLOUD_URL.
*/
#pragma once

namespace Mimicry {

constexpr bool kDebugMode = true;

} // namespace Mimicry
