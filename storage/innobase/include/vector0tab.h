/*****************************************************************************
Copyright (c) 2026, Oracle and/or its affiliates.
*****************************************************************************/
#pragma once
#include "vector0interface.h"
#ifndef UNIV_HOTBACKUP
/** Auxiliary-table IVF implementation of the common vector contract. */
const innobase_vector_backend *innobase_vector_ivf_aux_table_backend();
#endif
