/* tsh - A tiny shell program with job control (MP1 full, hardened)
 *
 * What this shell supports (brief):
 *   - Parse simple commands and pipelines: A | B | C [&]
 *   - Builtins: exit/quit, cd, jobs, bg, fg
 *   - One pipeline = one job (single process group PGID)
 *   - Foreground job owns the terminal; Ctrl-C/Z are delivered to FG PGID
 *   - Reap children on SIGCHLD; avoid zombies; handle stop/continue
 *   - Close unused pipe ends to avoid FD leaks / deadlocks
 */

#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <ctype.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <errno.h>
#include <termios.h>

#define MAXLINE    1024
#define MAXARGS     128
#define MAXJOBS      16
#define MAXJID    (1<<16)
#define MAXCMDS      16
#define MAXPROCS     64

/* job.state values */
#define UNDEF 0
#define FG    1
#define BG    2
#define ST    3

extern char **environ;
static char prompt[] = "tsh> ";
static int  verbose = 0;
static int  nextjid = 1;

/* Terminal ownership / shell's own process group */
static int   shell_tty = -1;
static pid_t shell_pgid = -1;

/* A pipeline is tracked as one job. We store:
 *  - pgid (and pid alias): the process group id for the job
 *  - jid: small shell-local id for fg/bg/jobs
 *  - state: FG/BG/ST
 *  - cmdline: original text (sanitized for display)
 *  - pids[] and nprocs: accounting for member processes
 */
struct job_t {
    pid_t pid;                /* stored as pgid (leader) */
    int   jid;
    int   state;              /* UNDEF/FG/BG/ST */
    char  cmdline[MAXLINE];   /* sanitized (no trailing &) */

    pid_t pgid;               /* == leader pid */
    int   nprocs;             /* alive process count */
    pid_t pids[MAXPROCS];     /* child PIDs */
};
static struct job_t jobs[MAXJOBS];

/* Prototypes */
static void   eval(char *cmdline);
static int    builtin_cmd(char **argv);
static void   do_bgfg(char **argv);
static void   waitfg(pid_t pgid);
static void   launch_pipeline(char ***argvv, int ncmds, int bg, const char *printline);

static void   sigchld_handler(int sig);
static void   sigtstp_handler(int sig);
static void   sigint_handler(int sig);
static void   sigquit_handler(int sig);

static void   clearjob(struct job_t *job);
static void   initjobs(struct job_t *jobs);
static int    addjob(struct job_t *jobs, pid_t pgid, int state, const char *cmdline);
static int    deletejob(struct job_t *jobs, pid_t pgid);
static pid_t  fgpid(struct job_t *jobs);
static struct job_t *getjobpid(struct job_t *jobs, pid_t pgid);
static struct job_t *getjobjid(struct job_t *jobs, int jid);
static int    pid2jid(pid_t pgid);
static void   listjobs(struct job_t *jobs);

static void   unix_error(const char *msg);
static void   app_error(const char *msg);
typedef void  handler_t(int);
static handler_t *Signal(int signum, handler_t *handler);

/* Utility: decimal digits only (no sign). Used by bg/fg argument parsing. */
static int  is_number(const char *s){ if(!s||!*s) return 0; for(;*s;s++) if(!isdigit((unsigned char)*s)) return 0; return 1; }
/* Utility: strip trailing '\n' from fgets input. */
static void rstrip_newline(char *s){ if(!s) return; size_t n=strlen(s); if(n && s[n-1]=='\n') s[n-1]='\0'; }

/* Trim leading/trailing spaces in-place; return new length. */
static int trim_inplace(char *s){
    if(!s) return 0;
    size_t n = strlen(s);
    size_t i = 0, j = n ? n-1 : 0;
    while (i<n && isspace((unsigned char)s[i])) i++;
    while (j+1>i && isspace((unsigned char)s[j])) j--;
    if (i>0) memmove(s, s+i, j+1-i+1);
    s[j+1-i] = '\0';
    return (int)strlen(s);
}

/* Detect and remove a trailing '&' that is outside quotes; set *bg if removed. */
static void strip_trailing_amp(char *line, int *bg){
    *bg = 0;
    int in_single = 0, in_double = 0, esc = 0;
    int last_amp = -1;
    for (int i=0; line[i]; ++i){
        char c = line[i];
        if (esc){ esc = 0; continue; }
        if (!in_double && c=='\''){ in_single = !in_single; continue; }
        if (!in_single && c=='"'){  in_double = !in_double; continue; }
        if (!in_single && !in_double && c=='\\'){ esc = 1; continue; }
        if (!in_single && !in_double && c=='&') last_amp = i;
    }
    if (last_amp < 0) return;
    int i = last_amp + 1;
    while (line[i] && isspace((unsigned char)line[i])) i++;
    if (line[i] != '\0') return; /* not trailing */
    if (last_amp == 0 || isspace((unsigned char)line[last_amp-1])) {
        line[last_amp] = '\0';
        int L = (int)strlen(line);
        while (L>0 && isspace((unsigned char)line[L-1])) line[--L] = '\0';
        *bg = 1;
    }
}

/* Tokenize a single command segment (no pipes). Handles simple quotes/escapes. */
static char** tokenize_segment(const char *seg){
    char **argv = calloc(MAXARGS, sizeof(char*));
    if(!argv) return NULL;
    int argc = 0;
    const char *p = seg;
    char buf[MAXLINE];
    int bi = 0;

    while (*p){
        while (isspace((unsigned char)*p)) p++;
        if (!*p) break;
        bi = 0;
        int in_single = 0, in_double = 0;
        while (*p){
            if (!in_single && !in_double && isspace((unsigned char)*p)) break;
            if (!in_double && *p=='\''){ in_single = !in_single; p++; continue; }
            if (!in_single && *p=='"'){  in_double = !in_double; p++; continue; }
            if (!in_single && !in_double && *p=='\\'){
                p++; if (!*p) break; buf[bi++] = *p++; continue;
            }
            buf[bi++] = *p++;
            if (bi >= MAXLINE-2) break;
        }
        buf[bi] = '\0';
        argv[argc] = strdup(buf);
        if(!argv[argc]){ for (int k=0;k<argc;k++) free(argv[k]); free(argv); return NULL; }
        argc++; if (argc >= MAXARGS-1) break;
    }
    argv[argc] = NULL;
    return argv;
}

/* Free argv arrays produced by parse_pipeline/tokenize_segment. */
static void free_argvv(char ***argvv, int ncmds){
    if(!argvv) return;
    for (int i=0;i<ncmds;i++){
        if(!argvv[i]) continue;
        for(int k=0; argvv[i][k]; k++) free(argvv[i][k]);
        free(argvv[i]);
    }
}

/* Split a command line into pipeline segments, respecting quotes and escapes.
 * Also detects a trailing '&' and returns bg=1 if present.
 * Returns 0 on success, -1 on syntax error (e.g., empty segment).
 */
static int parse_pipeline(char *line, char ***argvv, int *ncmds, int *bg){
    *ncmds=0; *bg=0; if(!line) return -1;
    rstrip_newline(line);
    trim_inplace(line);
    strip_trailing_amp(line, bg);

    int in_single = 0, in_double = 0, esc = 0;
    char *seg_start = line;

    for (int i=0;; ++i){
        char c = line[i];
        int end = (c == '\0');

        if (!end){
            if (esc){ esc = 0; continue; }
            if (!in_double && c=='\''){ in_single = !in_single; continue; }
            if (!in_single && c=='"'){  in_double = !in_double; continue; }
            if (!in_single && !in_double && c=='\\'){ esc = 1; continue; }
        }

        if (end || (!in_single && !in_double && c=='|')){
            if (!end) line[i] = '\0';
            if (trim_inplace(seg_start) == 0){
                fprintf(stderr, "syntax error near unexpected token `|'\n");
                return -1;
            }
            argvv[*ncmds] = tokenize_segment(seg_start);
            if (!argvv[*ncmds]) return -1;
            (*ncmds)++;
            if (*ncmds >= MAXCMDS){
                fprintf(stderr, "too many pipeline segments\n");
                return -1;
            }
            if (end) break;
            seg_start = line + i + 1;
        }
    }
    if (*ncmds == 0){
        fprintf(stderr, "empty command\n");
        return -1;
    }
    return 0;
}

/* Job table helpers */
static void clearjob(struct job_t *job){
    job->pid=0; job->jid=0; job->state=UNDEF; job->cmdline[0]='\0';
    job->pgid=0; job->nprocs=0;
    for(int i=0;i<MAXPROCS;i++) job->pids[i]=0;
}
static void initjobs(struct job_t *jobs){ for(int i=0;i<MAXJOBS;i++) clearjob(&jobs[i]); }

/* Allocate a job slot for pgid, set initial state/cmdline, assign a new jid.
 * Returns 1 on success, 0 if table is full or pgid invalid.
 */
static int addjob(struct job_t *jobs, pid_t pgid, int state, const char *cmdline){
    if (pgid < 1) return 0;
    for (int i=0;i<MAXJOBS;i++){
        if (jobs[i].pid == 0){
            jobs[i].pid = pgid;
            jobs[i].pgid= pgid;
            jobs[i].state = state;
            jobs[i].jid = nextjid++;
            if (nextjid > MAXJID) nextjid = 1;              /* wrap */
            strncpy(jobs[i].cmdline, cmdline, MAXLINE-1);
            jobs[i].cmdline[MAXLINE-1]='\0';
            jobs[i].nprocs = 0;
            for(int k=0;k<MAXPROCS;k++) jobs[i].pids[k]=0;
            return 1;
        }
    }
    printf("Tried to create too many jobs\n");
    return 0;
}

/* Delete a job by pgid. JIDs will continue to increase monotonically. */
static int deletejob(struct job_t *jobs, pid_t pgid){
    if (pgid < 1) return 0;
    for (int i=0;i<MAXJOBS;i++){
        if (jobs[i].pid == pgid){
            clearjob(&jobs[i]);
            return 1;
        }
    }
    return 0;
}

static pid_t fgpid(struct job_t *jobs){
    for (int i=0;i<MAXJOBS;i++)
        if (jobs[i].state == FG) return jobs[i].pid; /* stored as pgid */
    return 0;
}
static struct job_t *getjobpid(struct job_t *jobs, pid_t pgid){
    if (pgid < 1) return NULL;
    for (int i=0;i<MAXJOBS;i++)
        if (jobs[i].pid == pgid) return &jobs[i];
    return NULL;
}
static struct job_t *getjobjid(struct job_t *jobs, int jid){
    if (jid < 1) return NULL;
    for (int i=0;i<MAXJOBS;i++)
        if (jobs[i].jid == jid) return &jobs[i];
    return NULL;
}
static int pid2jid(pid_t pgid){
    if (pgid < 1) return 0;
    for (int i=0;i<MAXJOBS;i++)
        if (jobs[i].pid == pgid) return jobs[i].jid;
    return 0;
}

/* Print background and stopped jobs in "<jid>: <cmdline>" format. */
static void listjobs(struct job_t *jobs){
    for (int i=0;i<MAXJOBS;i++){
        if (jobs[i].pid != 0 && (jobs[i].state==BG || jobs[i].state==ST)) {
            size_t L=strlen(jobs[i].cmdline);
            int has_n = (L>0 && jobs[i].cmdline[L-1]=='\n');
            if (has_n) printf("%d: %s", jobs[i].jid, jobs[i].cmdline);
            else       printf("%d: %s\n", jobs[i].jid, jobs[i].cmdline);
        }
    }
}

/* Wrapper to install a handler with SA_RESTART. */
static handler_t *Signal(int signum, handler_t *handler){
    struct sigaction action, old_action;
    action.sa_handler = handler;
    sigemptyset(&action.sa_mask);
    action.sa_flags = SA_RESTART;
    if (sigaction(signum, &action, &old_action) < 0){
        fprintf(stdout, "Signal error: %s\n", strerror(errno));
        exit(1);
    }
    return old_action.sa_handler;
}

/* Forward Ctrl-C (SIGINT) to the foreground process group. */
static void sigint_handler(int sig){
    pid_t pg = fgpid(jobs);
    if (pg != 0) { if (kill(-pg, SIGINT) < 0) perror("kill(SIGINT)"); }
}
/* Forward Ctrl-Z (SIGTSTP) to the foreground process group. */
static void sigtstp_handler(int sig){
    pid_t pg = fgpid(jobs);
    if (pg != 0) { if (kill(-pg, SIGTSTP) < 0) perror("kill(SIGTSTP)"); }
}
/* Allow clean abort via SIGQUIT (optional). */
static void sigquit_handler(int sig){
    printf("Terminating after receipt of SIGQUIT signal\n");
    exit(1);
}

/* Find the job that contains a given child pid (search its pids[]). */
static struct job_t* find_job_containing_child(pid_t pid){
    for (int i = 0; i < MAXJOBS; i++) {
        if (jobs[i].jid == 0) continue;
        if (jobs[i].pgid == pid) return &jobs[i];
        for (int k = 0; k < MAXPROCS; k++) {
            if (jobs[i].pids[k] == pid) return &jobs[i];
        }
    }
    return NULL;
}

/* SIGCHLD handler:
 * - Reap children (WNOHANG|WUNTRACED|WCONTINUED)
 * - Mark ST on stop; BG on continue; delete job when last process exits.
 * - For FG jobs terminated by a signal (except SIGPIPE), print a notice.
 */
static void sigchld_handler(int sig){
    int olderr = errno;
    int status; pid_t pid;

    while ((pid = waitpid(-1, &status, WNOHANG | WUNTRACED | WCONTINUED)) > 0){
        struct job_t *job = find_job_containing_child(pid);
        if (!job){
            pid_t pg = -1;
            if ((pg = getpgid(pid)) > 0) job = getjobpid(jobs, pg);
        }
        if (!job) continue;

        if (WIFSTOPPED(status)){
            job->state = ST;
            fprintf(stdout, "Job %d stopped by signal %d\n", job->jid, WSTOPSIG(status));
            continue;
        }
        if (WIFCONTINUED(status)){
            if (job->state != FG) job->state = BG;
            continue;
        }

        /* Child exited or was killed. */
        for (int k=0; k<MAXPROCS; k++){
            if (job->pids[k] == pid) { job->pids[k] = 0; break; }
        }
        if (WIFSIGNALED(status)){
            int sigterm = WTERMSIG(status);
            if (job->state == FG && sigterm != SIGPIPE){
                fprintf(stdout, "Job %d terminated by signal %d\n", job->jid, sigterm);
            }
        }
        if (job->nprocs > 0) job->nprocs--;
        if (job->nprocs <= 0){
            deletejob(jobs, job->pgid);
        }
    }
    errno = olderr;
}

/* Block until the given pgid is no longer the foreground job.
 * We block SIGCHLD around the loop and use sigsuspend() to avoid the check/notify race.
 */
static void waitfg(pid_t pgid){
    sigset_t block, prev, empty;
    sigemptyset(&block);
    sigaddset(&block, SIGCHLD);
    sigprocmask(SIG_BLOCK, &block, &prev);

    sigemptyset(&empty);
    while (fgpid(jobs) == pgid){
        sigsuspend(&empty);
    }
    sigprocmask(SIG_SETMASK, &prev, NULL);
}

/* Fork/exec a pipeline, put all children in the same PGID, and either:
 *  - FG: attach terminal, wait, then restore shell's PGID; or
 *  - BG: print single job line.
 * 'printline' is the command text without a trailing '&' (for display).
 */
static void launch_pipeline(char ***argvv, int ncmds, int bg, const char *printline){
    if (ncmds < 1) return;

    int pipes[MAXCMDS-1][2];
    for (int i=0;i<ncmds-1;i++){
        if (pipe(pipes[i]) < 0) unix_error("pipe");
    }

    /* Avoid SIGCHLD races during setup. */
    sigset_t mask, prev;
    sigemptyset(&mask); sigaddset(&mask, SIGCHLD);
    sigprocmask(SIG_BLOCK, &mask, &prev);

    pid_t pgid = 0;

    for (int i=0;i<ncmds;i++){
        pid_t pid = fork();
        if (pid < 0) unix_error("fork");

        if (pid == 0){
            /* --- child ---: restore default handlers and signals */
            sigset_t empty; sigemptyset(&empty);
            sigprocmask(SIG_SETMASK, &empty, NULL);
            Signal(SIGINT,  SIG_DFL);
            Signal(SIGTSTP, SIG_DFL);
            Signal(SIGQUIT, SIG_DFL);
            Signal(SIGPIPE, SIG_DFL);

            /* Set process group: first child becomes leader; others join it. */
            if (pgid == 0){
                if (setpgid(0, 0) < 0 && errno != EACCES) perror("setpgid(child leader)");
            } else {
                if (setpgid(0, pgid) < 0 && errno != EACCES) perror("setpgid(child member)");
            }

            /* Connect pipes for stdin/stdout as needed. */
            if (i > 0)       { if (dup2(pipes[i-1][0], STDIN_FILENO)  < 0) perror("dup2 stdin"); }
            if (i < ncmds-1) { if (dup2(pipes[i][1],  STDOUT_FILENO) < 0) perror("dup2 stdout"); }
            for (int k=0;k<ncmds-1;k++){ close(pipes[k][0]); close(pipes[k][1]); }

            execvp(argvv[i][0], argvv[i]);
            fprintf(stderr, "%s: Command not found\n", argvv[i][0]);
            _exit(127);
        } else {
            /* --- parent ---: remember leader pid as pgid, group all children */
            if (pgid == 0) pgid = pid;
            if (setpgid(pid, pgid) < 0 && errno != EACCES) {
                perror("setpgid(parent)");
            }

            if (i==0){
                addjob(jobs, pgid, bg ? BG : FG, printline);
            }
            struct job_t *J = getjobpid(jobs, pgid);
            if (J){
                for (int t=0; t<MAXPROCS; t++){
                    if (J->pids[t] == 0) { J->pids[t] = pid; break; }
                }
                J->pgid = pgid;
            }
        }
    }

    /* Parent closes all its pipe FDs. */
    for (int i=0;i<ncmds-1;i++){ close(pipes[i][0]); close(pipes[i][1]); }

    /* Store final process count for this job. */
    {
        struct job_t *J = getjobpid(jobs, pgid);
        if (J){ J->nprocs = ncmds; J->pgid = pgid; }
    }

    /* Foreground: give terminal to job. */
    if (!bg){
        if (tcsetpgrp(shell_tty, pgid) < 0 && errno != ENOTTY) { }
    }

    /* Unblock SIGCHLD and proceed based on FG/BG. */
    sigprocmask(SIG_SETMASK, &prev, NULL);

    if (bg){
        struct job_t *J = getjobpid(jobs, pgid);
        if (J){
            int jid = J->jid;
            size_t L=strlen(J->cmdline);
            int has_n=(L>0 && J->cmdline[L-1]=='\n');
            if (has_n) printf("%d: %s", jid, J->cmdline);
            else       printf("%d: %s\n", jid, J->cmdline);
        }
    } else {
        waitfg(pgid);
        if (tcsetpgrp(shell_tty, shell_pgid) < 0 && errno != ENOTTY) { }
        fflush(stdout);
    }
}

/* Parse→maybe builtin→otherwise launch. Keeps a sanitized copy for job print. */
static void eval(char *cmdline){
    char original[MAXLINE];
    strncpy(original, cmdline, sizeof(original)-1);
    original[sizeof(original)-1]='\0';

    char line[MAXLINE];
    strncpy(line, cmdline, sizeof(line)-1);
    line[sizeof(line)-1]='\0';

    /* Ignore all-whitespace lines. */
    int only_ws=1; for(char *p=line; *p; ++p){ if(!isspace((unsigned char)*p)){ only_ws=0; break; } }
    if (only_ws) return;

    /* A cleaned job text for display (remove newline and trailing '&'). */
    char jobtext[MAXLINE];
    strncpy(jobtext, original, sizeof(jobtext)-1);
    jobtext[sizeof(jobtext)-1] = '\0';
    rstrip_newline(jobtext);
    int tmpbg=0; strip_trailing_amp(jobtext, &tmpbg);
    trim_inplace(jobtext);

    char **argvv[MAXCMDS] = {0};
    int ncmds=0, bg=0;
    if (parse_pipeline(line, argvv, &ncmds, &bg) < 0 || ncmds==0){
        free_argvv(argvv, ncmds);
        return;
    }

    /* Only single-segment lines can be builtins. */
    if (ncmds == 1){
        if (argvv[0] && argvv[0][0] && builtin_cmd(argvv[0])){
            free_argvv(argvv, ncmds);
            return;
        }
    }

    launch_pipeline(argvv, ncmds, bg, jobtext);
    free_argvv(argvv, ncmds);
}

/* Builtins:
 *  - exit/quit: terminate the shell
 *  - cd [dir]: change working directory (cd ~ uses $HOME)
 *  - jobs: list BG/ST jobs
 *  - bg %JID | bg PGID: continue a job in background
 *  - fg %JID | fg PGID: bring a job to foreground
 * Returns 1 if handled here, 0 otherwise.
 */
static int builtin_cmd(char **argv){
    if (!argv[0]) return 1;

    if (!strcmp(argv[0], "quit") || !strcmp(argv[0], "exit")) {
        exit(0);
    }
    if (!strcmp(argv[0], "cd")) {
        const char *dir = argv[1];
        if (!dir || !strcmp(dir,"~")) dir=getenv("HOME");
        if (!dir) { fprintf(stdout, "cd: HOME not set\n"); return 1; }
        if (chdir(dir) < 0) perror("cd");
        return 1;
    }
    if (!strcmp(argv[0], "jobs")) {
        listjobs(jobs);
        return 1;
    }
    if (!strcmp(argv[0], "bg") || !strcmp(argv[0], "fg")) {
        do_bgfg(argv);
        return 1;
    }
    if (!strcmp(argv[0], "&")) return 1; /* ignore stand-alone & */
    return 0;
}

/* bg/fg: accept %JID or a PGID. For fg, attach terminal, SIGCONT, wait, restore. */
static void do_bgfg(char **argv){
    if (!argv[1]) { printf("%s command requires PID or %%jobid\n", argv[0]); return; }

    struct job_t *job = NULL;

    if (argv[1][0]=='%'){
        int jid = atoi(argv[1]+1);
        if (jid<=0 || !(job=getjobjid(jobs,jid))){
            printf("%s: No such job\n", argv[1]); return;
        }
    } else if (is_number(argv[1])){
        pid_t pg = (pid_t)atoi(argv[1]);
        job = getjobpid(jobs, pg);
        if (!job){ printf("(%d): No such process\n", (int)pg); return; }
    } else {
        printf("%s: argument must be a PID or %%jobid\n", argv[0]); return;
    }

    if (!strcmp(argv[0], "bg")){
        if (kill(-job->pgid, SIGCONT) < 0) perror("kill(SIGCONT)");
        job->state = BG;
        size_t L=strlen(job->cmdline);
        int has_n=(L>0 && job->cmdline[L-1]=='\n');
        if (has_n) printf("%d: %s", job->jid, job->cmdline);
        else       printf("%d: %s\n", job->jid, job->cmdline);
    } else {
        if (tcsetpgrp(shell_tty, job->pgid) < 0 && errno != ENOTTY) { }
        if (kill(-job->pgid, SIGCONT) < 0) perror("kill(SIGCONT)");
        job->state = FG;
        waitfg(job->pgid);
        if (tcsetpgrp(shell_tty, shell_pgid) < 0 && errno != ENOTTY) { }
        fflush(stdout);
    }
}

/* main(): initialize process group/tty, install handlers, and run read/eval loop. */
int main(int argc, char **argv){
    int c; char cmdline[MAXLINE];
    int emit_prompt = 1;

    while ((c = getopt(argc, argv, "hvp")) != -1) {
        switch (c) {
            case 'h':
                printf("Usage: shell [-hvp]\n");
                printf("   -h   print this message\n");
                printf("   -v   print additional diagnostic information\n");
                printf("   -p   do not emit a command prompt\n");
                exit(0);
            case 'v': verbose = 1; break;
            case 'p': emit_prompt = 0; break;
            default:
                printf("Usage: shell [-hvp]\n"); exit(1);
        }
    }

    shell_tty = STDIN_FILENO;
    if (isatty(shell_tty)) {
        shell_pgid = getpid();
        if (setpgid(0, shell_pgid) < 0 && errno != EACCES) { perror("setpgid(shell)"); }
        if (tcsetpgrp(shell_tty, shell_pgid) < 0 && errno != ENOTTY) { }
        /* Ignore TTOU/TTIN so tcsetpgrp from background does not stop the shell. */
        Signal(SIGTTOU, SIG_IGN);
        Signal(SIGTTIN, SIG_IGN);
    } else {
        shell_pgid = getpgrp();
    }

    Signal(SIGINT,  sigint_handler);
    Signal(SIGTSTP, sigtstp_handler);
    Signal(SIGCHLD, sigchld_handler);
    Signal(SIGQUIT, sigquit_handler);

    initjobs(jobs);

    while (1){
        if (emit_prompt) { printf("%s", prompt); fflush(stdout); }
        if (!fgets(cmdline, MAXLINE, stdin)) {
            if (ferror(stdin)) app_error("fgets error");
            printf("\n"); /* EOF (Ctrl-D) */
            exit(0);
        }
        eval(cmdline);
        fflush(stdout);
    }
}

/* Minimal wrappers used by the starter style. */
static void unix_error(const char *msg){ fprintf(stdout, "%s: %s\n", msg, strerror(errno)); exit(1); }
static void app_error(const char *msg){ fprintf(stdout, "%s\n", msg); exit(1); }





