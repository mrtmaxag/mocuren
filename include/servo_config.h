#pragma once

/* 2x SG90 on the separate 5 V rail, common ground with the ESP32. */
#define SERVO_ENABLE 1

#define SERVO1_GPIO 4
#define SERVO2_GPIO 5

#define SERVO_PULSE_MIN_US  500
#define SERVO_PULSE_MAX_US  2400
#define SERVO_ANGLE_MIN     0
#define SERVO_ANGLE_MAX     180
#define SERVO_HOME_ANGLE    90
#define SERVO_SLEW_DEFAULT  0
#define SERVO_MAX_SLEW      1000

#define SERVO_PWM_FREQ_HZ   50
#define SERVO_PWM_PERIOD_US 20000

/* LEDC timer/channel indices, cast to the driver enums in servo.c. */
#define SERVO_LEDC_TIMER    0
#define SERVO_LEDC_CH_A     0
#define SERVO_LEDC_CH_B     1

/* Commands posted by the HTTP handlers and drained by the actuator task. */
#define SERVO_CMD_QUEUE_DEPTH 8

/* Servo-only task (core 0, below the network tasks). */
#define SERVO_TASK_CORE  0
#define SERVO_TASK_PRIO  3
#define SERVO_TASK_STACK 3072
#define SERVO_PERIOD_MS  5

#define SERVO_NVS_NAMESPACE "srv"
