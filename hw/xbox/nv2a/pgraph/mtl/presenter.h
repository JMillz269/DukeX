/*
 * Geforce NV2A PGRAPH Metal Renderer: CAMetalLayer presentation
 *
 * Plain C interface, so the Objective-C side needs no QEMU headers.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 */

#ifndef HW_XBOX_NV2A_PGRAPH_MTL_PRESENTER_H
#define HW_XBOX_NV2A_PGRAPH_MTL_PRESENTER_H

#include <stdbool.h>

typedef struct MtlPresenter MtlPresenter;

/* Returns NULL and sets *error to a static message on failure. */
MtlPresenter *mtl_presenter_create(void *metal_layer, const char **error);
void mtl_presenter_destroy(MtlPresenter *presenter);

/* Fill the next drawable with one color and present it. */
bool mtl_presenter_clear(MtlPresenter *presenter,
                         double red, double green, double blue);

#endif
