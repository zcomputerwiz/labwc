<!-- SPDX-License-Identifier: GPL-2.0-or-later -->
# D6a notes: hosted native client size mismatch against the group's hole

Today wexcomp **never clips, centres, or scales** a hosted native surface into
the frame's client hole. Depending on which phase the mismatch occurs in, the
hole/frame either **follows the native client**, **rejects** the request, or
**drops the group**:

1. **Automatic reconfigure (`configure_foreign` on an active group) — the hole
   and frame follow the native client.**
   In `reconfigure_commit` (`src/protocols/wex-scene.c:931-948`), when the
   native client commits a size smaller (e.g. terminal cell-grid snapping) or
   larger (e.g. native minimum size, up to 32768) than `resize->client`, the
   compositor overwrites `client->width`/`client->height` with
   `scene->native->current` (`wex-scene.c:934-935`), recomputes
   `resize->frame_width`/`frame_height` from the saved right/bottom margins
   (`wex-scene.c:936-937`), and sends `wlr_xdg_toplevel_set_size` to ask the
   frame to resize to match (`wex-scene.c:943-944`, up to 2 adjustments).
   Once the frame commits that size (within `extent_tolerance`), `scene->client`
   becomes the native's committed size (`wex-scene.c:955`), `apply_ring` recrops
   the four frame ring pieces around it (`wex-scene.c:188-210`, `961`), and
   `configured_foreign(..., ACTIVE)` is sent. If the frame does not follow
   within 2 s (`resize_timeout`, `wex-scene.c:741-751`), the group is dropped
   and `configured_foreign(..., NOT_READY)` is sent.

2. **Steady state (active group, outside a transaction) — the group is dropped.**
   In `native_committed` (`src/protocols/wex-scene.c:365-371`), any commit where
   `native->current.width != scene->client.width` or
   `native->current.height != scene->client.height` calls
   `wex_window_drop_scene` (`src/protocols/wex-window.c:126-136`), which detaches
   the group, restores the native window's SSD, hides the proxy frame, and sends
   `foreign_group(DETACHED)`.
   The only exceptions are two temporary keep-alive windows — while the frame's
   maximized state differs from `laid_out_maximized` (capped at 2 s,
   `wex-scene.c:331-352`) and while `output_scale != scene->scale`
   (`wex-scene.c:357-364`). During those brief windows the group is kept as-is:
   `native->scene_tree` stays anchored at the hole's top-left corner
   (`wex-scene.c:458`, `592`), stacked **above** the frame ring pieces
   (`wex-scene.c:208`) and **below** `frame->view->content_tree`
   (`wex-scene.c:209`), with no clip box, centring, or scaling — so a smaller
   native leaves the uncovered part of the hole transparent to the background,
   and a larger native overflows over the ring on the right/bottom until the
   reconfigure transaction runs.

3. **Initial group creation (`commit_foreign` / `configure_foreign` without an
   active group) — exact match required.**
   `wex_scene_create` (`src/protocols/wex-scene.c:375-393`) checks
   `native->current.width != client->width || native->current.height != client->height`
   (`wex-scene.c:384`) and refuses to create the group (`NOT_READY`) on any
   mismatch, smaller or larger.

4. **Interactive drag resize (`resize_foreign` / `commit_foreign_resize`) — the
   frame must match the native's actual committed size.**
   `wex_scene_commit_resize` (`src/protocols/wex-scene.c:1084-1095`) requires
   `client->width == scene->native->current.width` and
   `client->height == scene->native->current.height` (and equality with
   `resize->actual`), replying `RESIZE_STAGE_UNAVAILABLE` otherwise.

**Implication for D6:** sway-style centre-and-clip inside a fixed Win32 frame
hole does not exist in wexcomp today; if D6 wants the Win32 frame to keep its
own size when a terminal snaps smaller (or exceeds the hole), wexcomp would need
explicit clipping/positioning (or background fill) in `wex-scene.c` instead of
resizing the frame in `reconfigure_commit` and dropping on mismatch in
`native_committed`.
