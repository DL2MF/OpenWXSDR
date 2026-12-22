#pragma once

// Phil Karn's general Reed-Solomon decoder, as OpenWXTTGO uses it
// (rs41go_rs.cpp). RS41: symsize 8, gfpoly 0x11d, fcr 0, prim 1, 24 roots.
void* rs41go_init_rs_char(int symsize, int gfpoly, int fcr, int prim, int nroots, int pad);
int rs41go_decode_rs_char(void* arg, unsigned char* data, int* eras_pos, int no_eras);
void rs41go_free_rs_char(void* arg);
