#ifndef PARAM_H
#define PARAM_H

#include "course_sid.h"

#define NPROC       64                // maximum number of processes
#define NCPU        8                 // maximum number of CPUs
#define NOFILE      16                // open files per process
#define NFILE       100               // open files per system
#define NINODE      50                // maximum number of active i-nodes
#define NDEV        10                // maximum major device number
#define ROOTDEV     1                 // device number of file system root disk
#define MAXARG      32                // max exec arguments
#define MAXOPBLOCKS 10                // max # of blocks any FS op writes
#define LOGBLOCKS   LAB6_LOG_BLOCKS   // max data blocks in on-disk log (lab6)
#define NBUF        LAB6_BUF_SLOTS    // size of disk block cache (lab6)
#define FSSIZE      2000              // size of file system in blocks
#define MAXPATH     128               // maximum file path name
#define USERSTACK   1                 // user stack pages

#if LOGBLOCKS < MAXOPBLOCKS
#error "LOGBLOCKS must be >= MAXOPBLOCKS"
#endif

#endif // PARAM_H
