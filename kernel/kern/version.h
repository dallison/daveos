#pragma once

/*
 * DaveOS versions are stars, nearest the Sun first. The Sun is not a
 * version. Brown dwarfs and sub-brown dwarfs are not stars, so Luhman 16,
 * WISE 0855−0714, and the Epsilon Indi companions are skipped. White dwarfs
 * stay: they are stellar remnants. Components that share one distance stay
 * in component order (A, then B, then C).
 *
 * kDaveosRelease is the row in the field. The next version is the next row.
 * Distances are light-years (Gaia / Wikipedia "List of nearest stars").
 * Past the last row, append the next star by the same rule.
 */
struct DaveosStar {
  const char* name;
};

inline constexpr DaveosStar kDaveosStars[] = {
    {"Proxima Centauri"}, /* 4.25 */
    {"Rigil Kentaurus"},  /* 4.34  Alpha Centauri A */
    {"Toliman"},          /* 4.34  Alpha Centauri B */
    {"Barnard's Star"},   /* 5.96 */
    {"Wolf 359"},         /* 7.86 */
    {"Lalande 21185"},    /* 8.30 */
    {"Sirius"},           /* 8.71 */
    {"Sirius B"},         /* 8.71 */
    {"BL Ceti"},          /* 8.77  Luyten 726-8 A */
    {"UV Ceti"},          /* 8.77  Luyten 726-8 B */
    {"Ross 154"},         /* 9.71 */
    {"Ross 248"},         /* 10.31 */
    {"Epsilon Eridani"},  /* 10.47  Ran */
    {"Lacaille 9352"},    /* 10.72 */
    {"Ross 128"},         /* 11.01 */
    {"EZ Aquarii A"},     /* 11.11 */
    {"EZ Aquarii B"},     /* 11.11 */
    {"EZ Aquarii C"},     /* 11.11 */
    {"61 Cygni A"},       /* 11.40 */
    {"61 Cygni B"},       /* 11.40 */
    {"Procyon"},          /* 11.46 */
    {"Procyon B"},        /* 11.46 */
    {"Struve 2398 A"},    /* 11.49 */
    {"Struve 2398 B"},    /* 11.49 */
    {"GX Andromedae"},    /* 11.62  Groombridge 34 A */
    {"GQ Andromedae"},    /* 11.62  Groombridge 34 B */
    {"DX Cancri"},        /* 11.68 */
    {"Epsilon Indi"},     /* 11.87 */
    {"Tau Ceti"},         /* 11.91 */
    {"Gliese 1061"},      /* 11.98 */
    {"YZ Ceti"},          /* 12.12 */
    {"Luyten's Star"},    /* 12.35 */
    {"Teegarden's Star"}, /* 12.50 */
    {"Kapteyn's Star"},   /* 12.83 */
    {"Lacaille 8760"},    /* 12.95 */
};

inline constexpr unsigned kDaveosRelease = 0;

static_assert(kDaveosRelease < sizeof(kDaveosStars) / sizeof(kDaveosStars[0]));

[[nodiscard]] inline constexpr const char* daveos_release_name() {
  return kDaveosStars[kDaveosRelease].name;
}

/* 1 for Proxima Centauri. uname's version field prints this as "#1". */
[[nodiscard]] inline constexpr unsigned daveos_release_number() {
  return kDaveosRelease + 1;
}
