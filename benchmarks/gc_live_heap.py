"""Repeated full collections over live strings, bytes and shaped objects."""
import gc
import time


class Record:
    def __init__(self, value):
        self.value = value
        self.other = None


t0 = time.perf_counter()
strings = ["live-string-payload-" + str(i) for i in range(100000)]
blobs = [s.encode() for s in strings]
records = [Record(s) for s in strings]
for i in range(40):
    gc.collect()
assert records[-1].value == "live-string-payload-99999"
assert blobs[0] == b"live-string-payload-0"
print(f"Time = {time.perf_counter() - t0:.6f} s")
