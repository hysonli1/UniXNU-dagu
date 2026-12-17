# iPadOS Video Services (`package/drivers/Video/services`)

Holds IOKit services bridging `package/drivers/Video` (IRIS2 hardware core + codecs) to iPadOS 17.7.11 (21H461) media daemons (`videocodecd`, `mediaplaybackd`, `mediaserverd`):

- **M2–M4 (Decode)**: `AppleD5500` / `AppleD5500UserClient` (`HEVCSupported = true`, 8 selectors in `../include/AppleD5500Abi.h`)
- **M5 (Encode / Unified Spike)**: `AppleVideoToolboxParavirtualizationDriver` / `AppleVideoToolboxParavirtualizationUserClient`
