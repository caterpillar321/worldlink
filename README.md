# WorldLink

WorldLink is the Wayland compositor of [SekaiOS](https://github.com/caterpillar321/SekaiOS).
It is a fork of [labwc](https://github.com/labwc/labwc) 0.20.3 (by Johan Malm and the labwc contributors),
built on [SceneFX](https://github.com/wlrfx/scenefx) for blur, shadows and rounded corners.

The original labwc README is kept as [README.labwc.md](README.labwc.md). The license is unchanged
(GPL-2.0-only, see [LICENSE](LICENSE)), and the copyright notices of the original authors are kept.

## What the fork changes

The `sekai` branch is labwc 0.20.3 plus one commit per SekaiOS change, in the order they are applied:

- window and workspace animations, close/open/maximize animations matched to Windows 11
- a single SceneFX border ring with exact-coverage corners, rounded client-side-decorated windows and their shadows
- the `sekai_shell_v1` protocol (`protocols/sekai-shell-unstable-v1.xml`) used by the SekaiOS shell
  (window list, drag events, outputs, layers, gestures, magnifier, accessibility notices)
- accessibility: color filters, sticky keys, filter keys (bounce/slow keys) and a key monitor for the Orca screen reader
- layer blur rules and other SekaiOS configuration keys (`<core><sekai…>`, `<keyboard><sekai…>`)

The previous SekaiOS compositor, a fork of Hyprland 0.50.1, lives on as
[WorldLink Legacy](https://github.com/caterpillar321/worldlink-legacy).

Please report bugs in this fork here, not to the labwc project.
