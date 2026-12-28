/* Recorder and controller tests. No device dependency. */
static unsigned __int64 sim_us;
static unsigned __int64 stamp(void) { return sim_us * 733; }
static unsigned __int64 wall(void) { return sim_us; }
static unsigned __int64 frequency(void) { return 1000000; }

static int fail_open, fail_write, opened;
static const char *destination;
static FILE *capture;
static int open_capture(void)
{
    if (fail_open || fopen_s(&capture, destination, "wb")) return io_failed(1, "OPEN", 5);
    ++serial;
    ++opened;
    return 1;
}
static int write_bytes(const char *data, unsigned len)
{
    if (fail_write || fwrite(data, 1, len, capture) != len) return io_failed(2, "WRITE", 112);
    return 1;
}
static int close_capture(int complete)
{
    if (fclose(capture)) return io_failed(2, "CLOSE", 5);
    return complete;
}
