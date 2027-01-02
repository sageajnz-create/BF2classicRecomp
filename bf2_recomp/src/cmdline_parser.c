#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#  define _POSIX_C_SOURCE 200809L
#endif
#include "cmdline_parser.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#ifdef _WIN32
  #define RECOMP_SETENV(k, v) _putenv_s(k, v)
#else
  #include <strings.h>
  #define RECOMP_SETENV(k, v) setenv(k, v, 1)
  #define _stricmp strcasecmp
  #define _strnicmp strncasecmp
#endif

typedef struct {
    const char *cmdline;
    int argc;
    char **argv;
} RecompArgs;

/* Tokenizes command line while handling quotes */
static int get_next_token(RecompArgs *args, char *token_out, size_t max_len)
{
    if (args->argv) {
        if (args->argc == 0)
            return 0;
        snprintf(token_out, max_len, "%s", *args->argv++);
        args->argc--;
        return 1;
    }
    const char *p = args->cmdline;
    while (*p && isspace((unsigned char)*p)) p++;
    if (!*p) {
        args->cmdline = p;
        token_out[0] = '\0';
        return 0;
    }

    size_t idx = 0;
    int in_quote = 0;

    while (*p) {
        if (*p == '"') {
            in_quote = !in_quote;
            p++;
            continue;
        }
        if (!in_quote && isspace((unsigned char)*p)) {
            break;
        }
        if (idx + 1 < max_len) {
            token_out[idx++] = *p;
        }
        p++;
    }

    token_out[idx] = '\0';
    args->cmdline = p;
    return 1;
}

static void parse_args(RecompArgs *args)
{
    char token[1024];
    char next_val[1024];

    while (get_next_token(args, token, sizeof(token))) {
        /* Check for -connect <ip>[:<port>] */
        if (_stricmp(token, "-connect") == 0 || _stricmp(token, "--connect") == 0) {
            if (get_next_token(args, next_val, sizeof(next_val))) {
                char *colon = strchr(next_val, ':');
                if (colon) {
                    *colon = '\0';
                    const char *port_str = colon + 1;
                    RECOMP_SETENV("RECOMP_CONNECT_IP", next_val);
                    RECOMP_SETENV("RECOMP_CONNECT_PORT", port_str);
                    RECOMP_SETENV("RECOMP_CONNECT_PORT_EXPLICIT", "1");
                } else {
                    RECOMP_SETENV("RECOMP_CONNECT_IP", next_val);
                    RECOMP_SETENV("RECOMP_CONNECT_PORT", "3074");
                    RECOMP_SETENV("RECOMP_CONNECT_PORT_EXPLICIT", "0");
                }
            }
        }
        else if (_stricmp(token, "-name") == 0 || _stricmp(token, "--name") == 0 ||
                 _stricmp(token, "/name") == 0) {
            if (get_next_token(args, next_val, sizeof(next_val))) {
                RECOMP_SETENV("RECOMP_PLAYER_NAME", next_val);
            }
        }
        else if (_stricmp(token, "-session") == 0 || _stricmp(token, "--session") == 0) {
            if (get_next_token(args, next_val, sizeof(next_val))) {
                RECOMP_SETENV("RECOMP_SESSION_NAME", next_val);
            }
        }
        else if (_stricmp(token, "-net_port") == 0 || _stricmp(token, "--net_port") == 0 ||
                 _stricmp(token, "-port_base") == 0) {
            if (get_next_token(args, next_val, sizeof(next_val))) {
                RECOMP_SETENV("RECOMP_NET_PORT_BASE", next_val);
            }
        }
        else if (_stricmp(token, "-bind_ip") == 0 || _stricmp(token, "--bind_ip") == 0) {
            if (get_next_token(args, next_val, sizeof(next_val))) {
                RECOMP_SETENV("RECOMP_BIND_IP", next_val);
            }
        }
        /* Check for -fullscreen / -windowed */
        else if (_stricmp(token, "-fullscreen") == 0 || _stricmp(token, "--fullscreen") == 0) {
            RECOMP_SETENV("RECOMP_FULLSCREEN", "1");
        }
        else if (_stricmp(token, "-windowed") == 0 || _stricmp(token, "--windowed") == 0) {
            RECOMP_SETENV("RECOMP_FULLSCREEN", "0");
        }
        /* Check for -res <scale> */
        else if (_stricmp(token, "-res") == 0 || _stricmp(token, "--res") == 0 ||
                 _stricmp(token, "-res_scale") == 0) {
            if (get_next_token(args, next_val, sizeof(next_val))) {
                RECOMP_SETENV("RECOMP_RES_SCALE", next_val);
            }
        }
        /* Check for -aspect <ratio> */
        else if (_stricmp(token, "-aspect") == 0 || _stricmp(token, "--aspect") == 0) {
            if (get_next_token(args, next_val, sizeof(next_val))) {
                RECOMP_SETENV("RECOMP_ASPECT", next_val);
            }
        }
        /* Check for -mod <id> */
        else if (_stricmp(token, "-mod") == 0 || _stricmp(token, "--mod") == 0) {
            if (get_next_token(args, next_val, sizeof(next_val))) {
                RECOMP_SETENV("RECOMP_ACTIVE_MOD", next_val);
            }
        }
        /* Check for -fps <limit> */
        else if (_stricmp(token, "-fps") == 0 || _stricmp(token, "--fps") == 0) {
            if (get_next_token(args, next_val, sizeof(next_val))) {
                RECOMP_SETENV("RECOMP_FPS_LIMIT", next_val);
            }
        }
        /* Check for -show_fps / -noshow_fps */
        else if (_stricmp(token, "-show_fps") == 0) {
            RECOMP_SETENV("RECOMP_SHOW_FPS", "1");
        }
        else if (_stricmp(token, "-noshow_fps") == 0) {
            RECOMP_SETENV("RECOMP_SHOW_FPS", "0");
        }
        /* Disc files: link a folder or image for this run, or rerun setup */
        else if (_stricmp(token, "-game_dir") == 0 || _stricmp(token, "--game_dir") == 0 ||
                 _stricmp(token, "--game-dir") == 0) {
            if (get_next_token(args, next_val, sizeof(next_val))) {
                RECOMP_SETENV("RECOMP_GAME_DIR", next_val);
            }
        }
        else if (_stricmp(token, "-iso") == 0 || _stricmp(token, "--iso") == 0) {
            if (get_next_token(args, next_val, sizeof(next_val))) {
                RECOMP_SETENV("RECOMP_GAME_ISO", next_val);
            }
        }
        else if (_stricmp(token, "-setup") == 0 || _stricmp(token, "--setup") == 0) {
            RECOMP_SETENV("RECOMP_SETUP", "1");
        }
        /* RecompLauncher Easy Setup headless prepare mode */
        else if (_stricmp(token, "-prepare") == 0 || _stricmp(token, "--prepare") == 0) {
            RECOMP_SETENV("RECOMP_PREPARE", "1");
        }
        else if (_strnicmp(token, "--install-dir=", 14) == 0) {
            RECOMP_SETENV("RECOMP_INSTALL_DIR", token + 14);
        }
        else if (_strnicmp(token, "--install_dir=", 14) == 0) {
            RECOMP_SETENV("RECOMP_INSTALL_DIR", token + 14);
        }
        else if (_stricmp(token, "--install-dir") == 0 || _stricmp(token, "--install_dir") == 0 ||
                 _stricmp(token, "-install-dir") == 0 || _stricmp(token, "-install_dir") == 0) {
            if (get_next_token(args, next_val, sizeof(next_val))) {
                RECOMP_SETENV("RECOMP_INSTALL_DIR", next_val);
            }
        }
        else if (_strnicmp(token, "--game=", 7) == 0) {
            RECOMP_SETENV("RECOMP_PREPARE_GAME", token + 7);
        }
        else if (_strnicmp(token, "-game=", 6) == 0) {
            RECOMP_SETENV("RECOMP_PREPARE_GAME", token + 6);
        }
        else if (_stricmp(token, "--game") == 0 || _stricmp(token, "-game") == 0) {
            if (get_next_token(args, next_val, sizeof(next_val))) {
                RECOMP_SETENV("RECOMP_PREPARE_GAME", next_val);
            }
        }
    }
}

void parse_recomp_cmdline(const char *cmdline)
{
    if (cmdline) {
        RecompArgs args = { .cmdline = cmdline };
        parse_args(&args);
    }
}

void parse_recomp_args(int argc, char **argv)
{
    if (argc > 1) {
        RecompArgs args = { .argc = argc - 1, .argv = argv + 1 };
        parse_args(&args);
    }
}
