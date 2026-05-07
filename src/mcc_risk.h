//
// Created by thiagorigonatti on 29/04/26.
//

#ifndef RINHA_MCC_RISK_H
#define RINHA_MCC_RISK_H
#include "common.h"

int mcc_risk_load(const char *path);
float mcc_risk_get(const char *mcc);
float mcc_risk_get_code(int code);

#endif
