/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef LABWC_TOUCH_H
#define LABWC_TOUCH_H

struct seat;

void touch_init(struct seat *seat);
void touch_finish(struct seat *seat);
/* the fingers that are down come up where they were; their further events are nobody's */
void touch_drop_points(struct seat *seat);

#endif /* LABWC_TOUCH_H */
