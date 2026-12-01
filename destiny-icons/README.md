# Destiny module icons

SVG assets from [justrealmilk/destiny-icons](https://github.com/justrealmilk/destiny-icons),
revision `394ed051455e938f72ddd600d42cf87600ec7172`. This community collection
collects and remasters Destiny symbols. These replace BobLimt's original
Destiny-inspired drawings; they are not a claim of official Bungie endorsement.

Bungie Content © Bungie, Inc. All rights reserved. Destiny, the Destiny Logo,
Bungie and the Bungie logo are among the trademarks of Bungie, Inc.
The collection's accompanying license is preserved in `LICENSE`.

| Local SVG | Upstream SVG | Module |
| --- | --- | --- |
| destiny.svg | general/destiny.svg | 3074 |
| crucible.svg | factions/faction_crucible.svg | 27k |
| ghost.svg | general/ghost.svg | Reconnect |
| engram.svg | general/engram.svg | API Block |
| orbit.svg | general/traveller.svg | All 30k modes |
| stasis.svg | general/damage_stasis.svg | Game pause |
| load.svg | general/meditations.svg | Load manipulation |
| weasel.svg | general/power.svg | Weasel |
| reinject.svg | general/infuse.svg | Reinject |
| damage.svg | general/ammo-primary.svg | Shot Sync |
| flush.svg | general/damage_void.svg | Drip Flush |

No Titan class or ability icons are included. The Stasis symbol is the generic
damage-type icon, shared across classes.

Run `powershell -NoProfile -ExecutionPolicy Bypass -File assets/destiny-icons/generate.ps1`
from the repository root to regenerate `src/ui/DestinyIcons.h`. The SVG contours
are embedded in the executable, so previews and update packages need no additional
runtime files or downloads. The exporter preserves interior cutouts and normalizes
the silhouettes to a centered 24-unit grid. Runtime tint and display size follow the
existing overlay settings.
