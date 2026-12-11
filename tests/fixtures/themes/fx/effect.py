# Must never run: the theme did not opt in. Leaves a marker if it does.
import pathlib
pathlib.Path(__file__).with_name("ran").write_text("effect.py ran without run_effect_py")


def frame(t, ctx):
    return [(255, 0, 0)] * (ctx.zones * ctx.leds)
