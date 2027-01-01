/* Versions, the answer of GitHub, SHA-256, installation and return of the old program. */
#define _GNU_SOURCE
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "core/update.h"
#include "vendor/miniz.h"

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            printf("FAIL line %d: %s\n", __LINE__, #x);                                            \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)
#define SHA "3bc71057459c30c6f035af88dc9c34a86db2a1aac3265d5195f0678078a12501"
#define ASSET(v)                                                                                   \
    "{\"name\":\"audiopocketshelf.zip\",\"digest\":\"sha256:" SHA                                  \
    "\",\"browser_download_url\":\"https://github.com/misko903/abs-pocketbook/releases/download/"  \
    "v" v "/audiopocketshelf.zip\"}"

static char root[] = "/tmp/abs-update-XXXXXX";

static const char *in(const char *name)
{
    static char path[4][300];
    static int i;
    i = (i + 1) % 4;
    snprintf(path[i], sizeof path[i], "%s/%s", root, name);
    return path[i];
}

static void put(const char *name, const char *s)
{
    FILE *f = fopen(in(name), "wb");
    if (f) {
        fputs(s, f);
        fclose(f);
    }
}

static bool has(const char *name, const char *s)
{
    char b[100] = "";
    FILE *f = fopen(in(name), "rb");
    if (!f)
        return !s;
    b[fread(b, 1, sizeof b - 1, f)] = 0;
    fclose(f);
    return s && !strcmp(b, s);
}

static void pack(const char *extra, const char *program)
{
    remove(in("p.zip"));
    if (program)
        mz_zip_add_mem_to_archive_file_in_place(in("p.zip"),
                                                "applications/AudioPocketShelf/audiopocketshelf",
                                                program, strlen(program), NULL, 0, 6);
    mz_zip_add_mem_to_archive_file_in_place(in("p.zip"), extra, "text", 4, NULL, 0, 6);
}

/* Run from the root of the repository: it tries the scripts in assets/ too. */
int main(void)
{
    CHECK(abs_version_compare("0.2.0", "0.10.0") < 0 && abs_version_compare("1.0", "1.0.0") == 0 &&
          abs_version_compare("0.2.1", "0.2.0") > 0);
    CHECK(abs_version_compare("0.1.0", "dev-1234567") > 0);

    abs_release r;
    CHECK(abs_newest_release(
        "[{\"tag_name\":\"v0.2.0\",\"assets\":[" ASSET("0.2.0") "]},{\"tag_name\":\"v0.10.0\","
                                                                "\"prerelease\":true,\"assets\":"
                                                                "[" ASSET("0.10.0") "]},{\"tag_"
                                                                                    "name\":\"v0."
                                                                                    "11.0\","
                                                                                    "\"assets\":[]}"
                                                                                    ",{\"tag_"
                                                                                    "name\":\"v1."
                                                                                    "0\",\"draft\":"
                                                                                    "true,"
                                                                                    "\"assets\":"
                                                                                    "[" ASSET(
                                                                                        "1.0") "]}"
                                                                                               "]",
        &r));
    CHECK(!strcmp(r.version, "0.10.0") && strstr(r.url, "v0.10.0/") && !strcmp(r.sha256, SHA));
    CHECK(!abs_newest_release("[]", &r) && !abs_newest_release("<html>", &r) &&
          !abs_newest_release("{\"message\":\"limit\"}", &r));
    CHECK(!abs_newest_release(
        "[{\"tag_name\":\"v2\",\"assets\":[{\"name\":\"audiopocketshelf.zip\",\"digest\":"
        "\"sha256:" SHA
        "\",\"browser_download_url\":\"https://example.com/audiopocketshelf.zip\"}]}]",
        &r));

    /* the name the repository is going to have, and one that only starts like it */
#define AT(repo)                                                                                   \
    "[{\"tag_name\":\"v2\",\"assets\":[{\"name\":\"audiopocketshelf.zip\",\"digest\":"               \
    "\"sha256:" SHA "\",\"browser_download_url\":\"https://github.com/misko903/" repo              \
    "/releases/download/v2/audiopocketshelf.zip\"}]}]"
    CHECK(abs_newest_release(AT("audiopocketshelf"), &r) &&
          strstr(r.url, "misko903/audiopocketshelf/"));
    CHECK(!abs_newest_release(AT("audiopocketshelf-other"), &r));

    CHECK(mkdtemp(root));
    char sha[65], error[200];
    put("a", "abc");
    CHECK(abs_sha256_file(in("a"), sha) &&
          !strcmp(sha, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
    put("a", "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq");
    CHECK(abs_sha256_file(in("a"), sha) &&
          !strcmp(sha, "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"));

    mkdir(in("applications"), 0755);
    mkdir(in("applications/AudioPocketShelf"), 0755);
    put("applications/AudioPocketShelf/audiopocketshelf", "one");
    pack("applications/AudioPocketShelf/lang/xx.txt", "two");
    CHECK(abs_update_install(in("p.zip"), root, error, sizeof error));
    CHECK(has("applications/AudioPocketShelf/audiopocketshelf", "two") &&
          has("applications/AudioPocketShelf/audiopocketshelf.old", "one"));
    CHECK(has("applications/AudioPocketShelf/lang/xx.txt", "text") &&
          has("applications/AudioPocketShelf/lang/xx.txt.new", NULL));
    CHECK(has("applications/AudioPocketShelf/update.pending", ""));
    put("applications/AudioPocketShelf/miniz-LICENSE.txt", "MIT");
    abs_update_confirm(in("applications/AudioPocketShelf"));
    CHECK(has("applications/AudioPocketShelf/audiopocketshelf.old", NULL) &&
          has("applications/AudioPocketShelf/update.pending", NULL) &&
          has("applications/AudioPocketShelf/miniz-LICENSE.txt", NULL));

    /* refused packages change nothing */
    pack("applications/../system/x", "three");
    CHECK(!abs_update_install(in("p.zip"), root, error, sizeof error) &&
          has("applications/AudioPocketShelf/audiopocketshelf", "two") &&
          has("applications/AudioPocketShelf/audiopocketshelf.new", NULL));
    pack("applications/AudioPocketShelf/readme", NULL);
    CHECK(!abs_update_install(in("p.zip"), root, error, sizeof error) &&
          has("applications/AudioPocketShelf/readme", NULL) &&
          has("applications/AudioPocketShelf/audiopocketshelf", "two"));
    put("p.zip", "no zip");
    CHECK(!abs_update_install(in("p.zip"), root, error, sizeof error) &&
          has("applications/AudioPocketShelf/audiopocketshelf", "two"));

    /* the launcher: the first start of a new program is let through, a second one without a
     * confirmation is not */
    char command[1000];
    pack("applications/AudioPocketShelf/readme", "exit 1\n");
    CHECK(abs_update_install(in("p.zip"), root, error, sizeof error));
    snprintf(command, sizeof command,
             "sed 's|^D=.*|D=%s/applications/AudioPocketShelf|; s|^exec.*|exit 0|' "
             "assets/launcher.sh > %s/run && sh %s/run",
             root, root, root);
    CHECK(!system(command) && has("applications/AudioPocketShelf/audiopocketshelf", "exit 1\n") &&
          has("applications/AudioPocketShelf/update.tried", ""));
    CHECK(!system(command) && has("applications/AudioPocketShelf/audiopocketshelf", "two") &&
          has("applications/AudioPocketShelf/audiopocketshelf.old", NULL));
    CHECK(has("applications/AudioPocketShelf/update.pending", NULL) &&
          has("applications/AudioPocketShelf/update.tried", NULL));

    /* a package with another set of programs, and one with the same set */
    pack("applications/AudioPocketShelf/audiopocketshelf-allwinner", "script 1");
    CHECK(abs_update_install(in("p.zip"), root, error, sizeof error));
    CHECK(has("applications/AudioPocketShelf/audiopocketshelf.old", "two") &&
          has("applications/AudioPocketShelf/audiopocketshelf-allwinner", "text") &&
          has("applications/AudioPocketShelf/audiopocketshelf-allwinner.old", NULL));
    abs_update_confirm(in("applications/AudioPocketShelf"));
    put("applications/AudioPocketShelf/audiopocketshelf-allwinner", "allwinner 1");
    put("applications/AudioPocketShelf/audiopocketshelf-rk3566", "rk3566 1");
    pack("applications/AudioPocketShelf/audiopocketshelf-allwinner", "script 2");
    mz_zip_add_mem_to_archive_file_in_place(in("p.zip"),
                                            "applications/AudioPocketShelf/audiopocketshelf-rk3566",
                                            "text", 4, NULL, 0, 6);
    CHECK(abs_update_install(in("p.zip"), root, error, sizeof error));
    CHECK(has("applications/AudioPocketShelf/audiopocketshelf", "script 2") &&
          has("applications/AudioPocketShelf/audiopocketshelf-rk3566", "text") &&
          has("applications/AudioPocketShelf/audiopocketshelf-rk3566.old", "rk3566 1"));
    snprintf(command, sizeof command, "sh %s/run && sh %s/run", root, root);
    CHECK(!system(command)); /* not confirmed: all three return */
    CHECK(has("applications/AudioPocketShelf/audiopocketshelf", "script 1") &&
          has("applications/AudioPocketShelf/audiopocketshelf-allwinner", "allwinner 1") &&
          has("applications/AudioPocketShelf/audiopocketshelf-rk3566", "rk3566 1"));
    CHECK(has("applications/AudioPocketShelf/audiopocketshelf.old", NULL) &&
          has("applications/AudioPocketShelf/audiopocketshelf-allwinner.old", NULL) &&
          has("applications/AudioPocketShelf/update.pending", NULL));
    CHECK(abs_update_install(in("p.zip"), root, error, sizeof error));
    remove(in("applications/AudioPocketShelf/audiopocketshelf-rk3566")); /* the power went off in
                                                                            the middle */
    snprintf(command, sizeof command, "sh %s/run", root);
    CHECK(!system(command) && has("applications/AudioPocketShelf/audiopocketshelf", "script 1") &&
          has("applications/AudioPocketShelf/audiopocketshelf-rk3566", "rk3566 1"));
    CHECK(abs_update_install(in("p.zip"), root, error, sizeof error));
    abs_update_confirm(in("applications/AudioPocketShelf"));
    CHECK(has("applications/AudioPocketShelf/audiopocketshelf-allwinner.old", NULL) &&
          has("applications/AudioPocketShelf/audiopocketshelf-rk3566.old", NULL) &&
          !system(command) && has("applications/AudioPocketShelf/audiopocketshelf", "script 2"));

    /* the choice of the program: assets/audiopocketshelf.sh */
    put("applications/AudioPocketShelf/audiopocketshelf-allwinner", "#!/bin/sh\necho allwinner\n");
    put("applications/AudioPocketShelf/audiopocketshelf-rk3566",
        "#!/bin/sh\n[ \"$1\" = --check ] || echo rk3566\n");
    static const char *const cases[][2] = {{"a", "rk3566\n"}, {"nothing", "allwinner\n"}};
    for (int i = 0; i < 3; i++) {
        if (i == 2)
            put("applications/AudioPocketShelf/audiopocketshelf-rk3566",
                "#!/bin/sh\nexit 127\n"); /* its libraries are missing */
        snprintf(command, sizeof command,
                 "chmod 755 %s/applications/AudioPocketShelf/audiopocketshelf-*; sed "
                 "'s|^D=.*|D=%s/applications/AudioPocketShelf|; s|/lib/ld-linux-armhf.so.3|%s/%s|' "
                 "assets/choose.sh > %s/choose && sh %s/choose > %s/chosen",
                 root, root, root, cases[i % 2][0], root, root, root);
        CHECK(!system(command) && has("chosen", i == 2 ? "allwinner\n" : cases[i][1]));
    }
    snprintf(command, sizeof command, "rm -r %s", root);
    CHECK(!system(command));
    puts("update: ok");
    return 0;
}
