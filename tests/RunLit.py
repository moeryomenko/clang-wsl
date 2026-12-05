import multiprocessing
import runpy
import sys

if __name__ == "__main__":
    # lit uses a process pool even with one worker. Fork mode does not need
    # the Unix socket used by Python 3.14's forkserver mode.
    multiprocessing.set_start_method("fork")
    del sys.argv[0]
    runpy.run_path(sys.argv[0], run_name="__main__")
