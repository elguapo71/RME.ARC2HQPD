Build Command:\

make clean\
qmake6 "CONFIG+=c++20"\
make -j$(nproc)

## Supported Macro Parameters

| JSON Key | Data Type | Description | Example |
|---|---|---|---|
| `input` | String | HQPlayer input source | `"DANTE 48KHz"` |
| `mode` | String | Output mode: PCM or SDM (DSD) | `"SDM"` |
| `rate` | Integer | Output sample rate in Hz | `11289600` |
| `filter_1x` | String | Upsampling filter for 1x source rates | `"poly-sinc-aclean-xtr"` |
| `filter_nx` | String | Upsampling filter for Nx source rates | `"poly-sinc-aclean-xtr"` |
| `shaper` | String | PCM noise shaper / dither or SDM modulator | `"ASDM5EC-fast"` |
| `matrix` | String | Pipeline Matrix profile name | `"9.1.4 SMAART PEQ WITH XO"` |

### Macro Configuration Example

```json
"macros": {
    "1": {
        "input": "DANTE 48KHz",
        "mode": "PCM",
        "rate": 352800,
        "filter_1x": "poly-sinc-aclean-xtr",
        "filter_nx": "poly-sinc-aclean-xtr",
        "shaper": "TPDF",
        "matrix": "9.1.4 SMAART PEQ WITH XO"
    },
    "2": {
        "input": "DANTE 48KHz",
        "mode": "SDM",
        "rate": 11289600,
        "filter_1x": "poly-sinc-aclean-xtr",
        "filter_nx": "poly-sinc-aclean-xtr",
        "shaper": "ASDM5EC-fast",
        "matrix": "9.1.4 SMAART PEQ WITH XO"
    },
    "3": {},
    "4": {}
}
```

All seven parameters should be specified in each non-empty
macro. An empty macro object (`{}`) disables the corresponding
macro button.

### Macro Execution Behavior

| Parameter Change | Explicit Playback Stop |
|---|:---:|
| PCM → SDM | Yes |
| SDM → PCM | Yes |
| PCM → PCM | No |
| SDM → SDM | No |
| Input Source | No |
| Output Sample Rate | No |
| Filter 1x | No |
| Filter Nx | No |
| Noise Shaper / Dither | No |
| SDM Modulator | No |
| Pipeline Matrix Profile | No |

Starting with V6.1, macros are executed on-the-fly unless
a transition between PCM and SDM output modes is required.

> [!NOTE]
> On-the-fly configuration means that ARC-HQPD does not
> explicitly issue a Stop command. HQPlayer may still
> briefly interrupt audio output when reconfiguring its
> DSP pipeline.

### Global Macro Option

| JSON Key | Data Type | Default | Description |
|---|---|---|---|
| `resume_playback` | Boolean | `false` | Automatically resumes playback after a PCM/SDM mode transition if playback was active before the transition. |

### Macro Features

- **Dynamic Parameter Resolution** — Parameter names and
  supported values are dynamically resolved through the
  HQPlayer Control API rather than hard-coded numerical
  indices.

- **On-the-fly Configuration** — Playback is explicitly
  stopped only when switching between PCM and SDM
  output modes.

- **Configuration Profile Independence** — Macros can
  operate under different HQPlayer Configuration Profiles,
  provided that the requested parameters are available
  within the active profile.

### Current Limitations

- Loading a different HQPlayer Configuration Profile
  through a macro is not currently supported.
- Volume adjustment is handled separately from macros.
- `resume_playback` is a global configuration option,
  not an individual macro parameter.
