/*
 * acpiioct.h - the structures of an evaluated _DSM, for the host test
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#ifndef TEST_ACPIIOCT_H
#define TEST_ACPIIOCT_H

typedef struct {
    USHORT Type, DataLength;
    union { ULONG Argument; UCHAR Data[4]; };
} ACPI_METHOD_ARGUMENT, *PACPI_METHOD_ARGUMENT;
typedef struct {
    ULONG Signature;
    char MethodName[4];
    ULONG Size, ArgumentCount;
    ACPI_METHOD_ARGUMENT Argument[1];
} ACPI_EVAL_INPUT_BUFFER_COMPLEX, *PACPI_EVAL_INPUT_BUFFER_COMPLEX;
typedef struct {
    ULONG Signature, Length, Count;
    ACPI_METHOD_ARGUMENT Argument[1];
} ACPI_EVAL_OUTPUT_BUFFER, *PACPI_EVAL_OUTPUT_BUFFER;

#define ACPI_EVAL_INPUT_BUFFER_COMPLEX_SIGNATURE 1u
#define ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE 2u
#define ACPI_METHOD_ARGUMENT_INTEGER 0
#define ACPI_METHOD_ARGUMENT_BUFFER 2
#define ACPI_METHOD_ARGUMENT_PACKAGE_EX 4
#define ACPI_METHOD_ARGUMENT_LENGTH(n) (4u + ((n) > 4u ? (n) : 4u))
#define ACPI_METHOD_NEXT_ARGUMENT(a) \
    ((PACPI_METHOD_ARGUMENT)((UCHAR *)(a) + ACPI_METHOD_ARGUMENT_LENGTH((a)->DataLength)))
#define ACPI_METHOD_SET_ARGUMENT_INTEGER(a, v) \
    ((a)->Type = ACPI_METHOD_ARGUMENT_INTEGER, (a)->DataLength = 4, (a)->Argument = (v))
#define ACPI_METHOD_SET_ARGUMENT_BUFFER(a, p, n) \
    ((a)->Type = ACPI_METHOD_ARGUMENT_BUFFER, (a)->DataLength = (n), (void)memcpy((a)->Data, (p), (n)))

#endif
