#ifndef MD_BT_H
#define MD_BT_H

/* Bring up CYW43439 + Bluepad32 on core 0. Returns if the radio init fails.
 * On success, runs the BTstack loop and does not return. */
void md_bt_start(void);

#endif
