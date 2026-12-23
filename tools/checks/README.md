# Tests without Windows and without a board

```sh
tools/checks/run.sh
```

It needs bash, python3, make and gcc, takes about a minute at most and prints a table. `tools/checks/run.sh inf` runs only the tests with "inf" in their name. The same script runs for every push and pull request.

| Test | What it catches |
| --- | --- |
| `inf-files` | an INF that names a section, file or text that is not there, a DriverVer Windows cannot rank |
| `scripts` | `.cmd` files with Unix line ends, a `goto` without its label |
| `interrupts` | a kernel routine that an interrupt routine may not call |
| `interface` | a changed size or range rule of the driver interface |
| `jobs`, `two-devices` | the test program's jobs and buffers, on a made-up NPU |

**A line "known: ..."** does not fail the run; `known.txt` gives the reason.

`inf.py`, `scripts.py` and `isr.py` are the same files as in [woa-rockchip](https://github.com/gahingwoo/woa-rockchip): change them there and copy them.
