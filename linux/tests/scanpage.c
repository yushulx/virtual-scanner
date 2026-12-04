/*
 * scanpage.c - scans one page through a SANE backend shared object.
 *
 * It does what libsane's dll frontend does for a single scan (dlopen the
 * backend, resolve its sane_<backend>_* entry points, open the device, start a
 * job, read until EOF) and writes the page as PNM. That makes it possible to
 * prove that a *packaged* backend really produces an image - including the
 * foreign architecture builds that can only run under qemu-user.
 *
 *   ./scanpage /usr/lib/<multiarch>/sane/libsane-custom_scanner.so.1 out.pnm
 *
 * The image folder and every other setting come from the usual environment
 * variables (CUSTOM_SCANNER_IMAGE_DIR, ...) and configuration files.
 */

#include <sane/sane.h>

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DIE(...)                                  \
  do {                                            \
    fprintf (stderr, "scanpage: " __VA_ARGS__);   \
    fputc ('\n', stderr);                         \
    exit (1);                                     \
  } while (0)

/* Copies a dlsym() result into a function pointer without upsetting -Wall. */
#define RESOLVE(symbol, target)                                     \
  do {                                                              \
    void *address_ = dlsym (handle, symbol);                        \
    if (!address_)                                                  \
      DIE ("%s is not exported by %s", symbol, path);               \
    memcpy (&(target), &address_, sizeof (target));                 \
  } while (0)

static const char *status_name (SANE_Status status)
{
  switch (status)
    {
    case SANE_STATUS_GOOD:          return "GOOD";
    case SANE_STATUS_UNSUPPORTED:   return "UNSUPPORTED";
    case SANE_STATUS_CANCELLED:     return "CANCELLED";
    case SANE_STATUS_DEVICE_BUSY:   return "DEVICE_BUSY";
    case SANE_STATUS_INVAL:         return "INVAL";
    case SANE_STATUS_EOF:           return "EOF";
    case SANE_STATUS_JAMMED:        return "JAMMED";
    case SANE_STATUS_NO_DOCS:       return "NO_DOCS";
    case SANE_STATUS_COVER_OPEN:    return "COVER_OPEN";
    case SANE_STATUS_IO_ERROR:      return "IO_ERROR";
    case SANE_STATUS_NO_MEM:        return "NO_MEM";
    case SANE_STATUS_ACCESS_DENIED: return "ACCESS_DENIED";
    default:                        return "?";
    }
}

/* "libsane-custom_scanner.so.1" -> "custom_scanner" */
static void backend_name (const char *path, char *out, size_t out_size)
{
  const char *base = strrchr (path, '/');
  const char *end;
  size_t      length;

  base = base ? base + 1 : path;
  if (strncmp (base, "libsane-", 8) != 0)
    DIE ("%s does not look like a SANE backend (libsane-<backend>.so)", path);

  base  += 8;
  end    = strstr (base, ".so");
  if (!end)
    DIE ("%s does not look like a SANE backend (libsane-<backend>.so)", path);

  length = (size_t) (end - base);
  if (length == 0 || length + 1 > out_size)
    DIE ("the backend name in %s is empty", path);

  memcpy (out, base, length);
  out[length] = '\0';
  for (char *c = out; *c; c++)
    if (*c == '-')
      *c = '_';
}

int main (int argc, char **argv)
{
  const char *path;
  const char *out_path;
  char        name[128];
  char        symbol[192];
  char       *base;
  void       *handle;
  FILE       *out;
  SANE_Int    version = 0;
  SANE_Status status;
  SANE_Handle device = NULL;
  SANE_Parameters parameters = { 0 };
  unsigned char  *pixels;
  unsigned char   chunk[65536];
  size_t          used = 0;
  size_t          capacity = 0;
  size_t          expected;
  unsigned long long hash = 0xcbf29ce484222325ULL;  /* FNV-1a */
  int             minimum = 255;
  int             maximum = 0;
  unsigned long long sum = 0;

  SANE_Status (*backend_init) (SANE_Int *, SANE_Auth_Callback);
  SANE_Status (*backend_get_devices) (const SANE_Device ***, SANE_Bool);
  SANE_Status (*backend_open) (SANE_String_Const, SANE_Handle *);
  SANE_Status (*backend_start) (SANE_Handle);
  SANE_Status (*backend_get_parameters) (SANE_Handle, SANE_Parameters *);
  SANE_Status (*backend_read) (SANE_Handle, SANE_Byte *, SANE_Int, SANE_Int *);
  void        (*backend_cancel) (SANE_Handle);
  void        (*backend_close) (SANE_Handle);
  void        (*backend_exit) (void);

  if (argc != 3)
    {
      fprintf (stderr, "usage: %s <libsane-<backend>.so> <out.pnm>\n", argv[0]);
      return 2;
    }
  path      = argv[1];
  out_path  = argv[2];

  handle = dlopen (path, RTLD_NOW | RTLD_LOCAL);
  if (!handle)
    DIE ("cannot load %s: %s", path, dlerror ());

  backend_name (path, name, sizeof (name));

#define SYMBOL(suffix, target)                     \
  do {                                             \
    snprintf (symbol, sizeof (symbol), "sane_%s_" suffix, name); \
    RESOLVE (symbol, target);                      \
  } while (0)

  SYMBOL ("init", backend_init);
  SYMBOL ("get_devices", backend_get_devices);
  SYMBOL ("open", backend_open);
  SYMBOL ("start", backend_start);
  SYMBOL ("get_parameters", backend_get_parameters);
  SYMBOL ("read", backend_read);
  SYMBOL ("cancel", backend_cancel);
  SYMBOL ("close", backend_close);
  SYMBOL ("exit", backend_exit);
#undef SYMBOL

  status = backend_init (&version, NULL);
  if (status != SANE_STATUS_GOOD)
    DIE ("%s: init failed: %s", name, status_name (status));

  {
    const SANE_Device **devices = NULL;

    status = backend_get_devices (&devices, SANE_TRUE);
    if (status != SANE_STATUS_GOOD)
      DIE ("%s: get_devices failed: %s", name, status_name (status));
    if (!devices || !devices[0])
      DIE ("%s: no device reported - is the image folder empty?", name);

    printf ("device=%s vendor=%s model=%s\n", devices[0]->name,
            devices[0]->vendor ? devices[0]->vendor : "",
            devices[0]->model ? devices[0]->model : "");

    status = backend_open (devices[0]->name, &device);
    if (status != SANE_STATUS_GOOD)
      DIE ("%s: open failed: %s", name, status_name (status));
  }

  status = backend_start (device);
  if (status != SANE_STATUS_GOOD)
    DIE ("%s: start failed: %s", name, status_name (status));

  /* A real frontend asks for the parameters after sane_start, they are final
     once the page is set up. */
  status = backend_get_parameters (device, &parameters);
  if (status != SANE_STATUS_GOOD)
    DIE ("%s: get_parameters failed: %s", name, status_name (status));

  expected = (size_t) parameters.bytes_per_line * (size_t) parameters.lines;
  capacity = expected ? expected : 65536;
  pixels   = malloc (capacity);
  if (!pixels)
    DIE ("out of memory");

  for (;;)
    {
      SANE_Int    received = 0;
      SANE_Status read_status;

      read_status = backend_read (device, chunk, (SANE_Int) sizeof (chunk), &received);
      if (read_status == SANE_STATUS_EOF || read_status == SANE_STATUS_NO_DOCS)
        break;
      if (read_status != SANE_STATUS_GOOD)
        DIE ("%s: read failed: %s", name, status_name (read_status));
      if (received <= 0)
        break;

      if (used + (size_t) received > capacity)
        {
          capacity = (used + (size_t) received) * 2;
          base     = realloc (pixels, capacity);
          if (!base)
            DIE ("out of memory");
          pixels = (unsigned char *) base;
        }
      memcpy (pixels + used, chunk, (size_t) received);
      used += (size_t) received;
    }

  backend_cancel (device);
  backend_close (device);
  backend_exit ();

  if (used == 0)
    DIE ("%s: the backend returned no data", name);
  if (expected && used < expected)
    DIE ("%s: short page: %zu of %zu bytes", name, used, expected);

  for (size_t i = 0; i < used; i++)
    {
      hash ^= pixels[i];
      hash *= 0x100000001b3ULL;
      sum  += pixels[i];
      if (pixels[i] < minimum) minimum = pixels[i];
      if (pixels[i] > maximum) maximum = pixels[i];
    }

  out = fopen (out_path, "wb");
  if (!out)
    DIE ("cannot write %s", out_path);

  if (parameters.depth == 1)
    fprintf (out, "P4\n%u %u\n", (unsigned) parameters.pixels_per_line,
             (unsigned) parameters.lines);
  else if (parameters.format == SANE_FRAME_RGB)
    fprintf (out, "P6\n%u %u\n255\n", (unsigned) parameters.pixels_per_line,
             (unsigned) parameters.lines);
  else
    fprintf (out, "P5\n%u %u\n255\n", (unsigned) parameters.pixels_per_line,
             (unsigned) parameters.lines);

  if (fwrite (pixels, 1, used, out) != used)
    DIE ("cannot write %s", out_path);
  fclose (out);

  printf ("format=%s depth=%d width=%u height=%u bytes_per_line=%u\n",
          parameters.format == SANE_FRAME_RGB ? "RGB" : "GRAY",
          parameters.depth, (unsigned) parameters.pixels_per_line,
          (unsigned) parameters.lines, (unsigned) parameters.bytes_per_line);
  printf ("pixels min=%d max=%d mean=%lu\n", minimum, maximum,
          (unsigned long) (sum / used));
  printf ("hash=0x%016llx\n", hash);
  printf ("wrote=%s size=%zu expected=%zu\n", out_path, used, expected);

  free (pixels);
  dlclose (handle);
  return (minimum == maximum) ? 3 : 0;  /* a uniform page means no image */
}
