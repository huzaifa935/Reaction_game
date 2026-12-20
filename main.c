#include <stdint.h>
#include <stdlib.h>

#include "tm4c123gh6pm.h"
#include "port.h"
#include "pll.h"
#include "systick.h"

/* System and game timing */
#define SYSTEM_CLOCK_HZ       80000000U
#define SYSTEM_TICK_MS        1U
#define DEBOUNCE_INTERVAL_MS  10U
#define DEBOUNCE_SAMPLES      4U
#define READY_MIN_MS          2000U
#define READY_MAX_MS          5000U
#define GO_TIMEOUT_MS         3000U
#define TIE_TOLERANCE_MS      1U
#define LED_BLINK_MS          1000U

typedef enum {
    STATE_IDLE,
    STATE_READY,
    STATE_GO,
    STATE_LOCKOUT,
    STATE_TIE,
    STATE_FALSE_START
} game_state_t;

typedef enum {
    BUTTON_IDLE,
    BUTTON_DEBOUNCE,
    BUTTON_HELD
} button_state_t;

typedef struct {
    volatile button_state_t state;
    uint8_t low_count;
    uint8_t high_count;
} button_t;

typedef struct {
    button_t button;

    volatile uint32_t edge_time;
    volatile game_state_t edge_phase;

    uint8_t false_start;
    uint8_t valid_hit;
} player_t;

extern volatile uint32_t count_ms;

static volatile game_state_t game_state = STATE_IDLE;

static button_t sw1;
static button_t sw2;

static player_t player1;
static player_t player2;

static uint8_t winner = 0U;

static uint32_t last_blink_time = 0U;
static uint32_t last_debounce_time = 0U;
static uint32_t ready_start_time = 0U;
static uint32_t go_start_time = 0U;
static uint32_t ready_delay = 0U;


/* Confirm a press or release using consecutive GPIO samples. */
static uint8_t button_debounce(
    volatile uint32_t *data,
    volatile uint32_t *icr,
    volatile uint32_t *imr,
    uint32_t pin,
    button_t *button)
{
    if (button->state == BUTTON_IDLE)
        return 0U;

    if ((*data & pin) == 0U)
    {
        button->high_count = 0U;

        if (button->state == BUTTON_DEBOUNCE)
        {
            button->low_count++;

            if (button->low_count >= DEBOUNCE_SAMPLES)
            {
                button->low_count = 0U;
                button->state = BUTTON_HELD;

                return 1U;
            }
        }
    }
    else
    {
        button->low_count = 0U;
        button->high_count++;

        if (button->high_count >= DEBOUNCE_SAMPLES)
        {
            button->high_count = 0U;
            button->state = BUTTON_IDLE;

            *icr = pin;
            *imr |= pin;
        }
    }

    return 0U;
}


/* Onboard switch interrupt handler. */
void gpio_portf_int(void)
{
    uint32_t status;

    status = GPIO_PORTF_MIS_R & (SW1 | SW2);

    GPIO_PORTF_IM_R &= ~status;
    GPIO_PORTF_ICR_R = status;

    if (status & SW1)
        sw1.state = BUTTON_DEBOUNCE;

    if (status & SW2)
        sw2.state = BUTTON_DEBOUNCE;
}


/* Capture the initial edge before software debounce. */
void gpio_porte_int(void)
{
    uint32_t status;

    status = GPIO_PORTE_MIS_R & SWITCH1;

    if (status == 0U)
        return;

    GPIO_PORTE_IM_R &= ~status;
    GPIO_PORTE_ICR_R = status;

    player1.edge_time = count_ms;
    player1.edge_phase = game_state;
    player1.button.state = BUTTON_DEBOUNCE;
}


void gpio_portb_int(void)
{
    uint32_t status;

    status = GPIO_PORTB_MIS_R & SWITCH2;

    if (status == 0U)
        return;

    GPIO_PORTB_IM_R &= ~status;
    GPIO_PORTB_ICR_R = status;

    player2.edge_time = count_ms;
    player2.edge_phase = game_state;
    player2.button.state = BUTTON_DEBOUNCE;
}


static uint8_t debounce_pending(void)
{
    return (player1.button.state == BUTTON_DEBOUNCE) ||
           (player2.button.state == BUTTON_DEBOUNCE);
}


static void set_onboard_led(uint32_t led)
{
    GPIO_PORTF_DATA_R =
        (GPIO_PORTF_DATA_R &
        ~(RED_LED | GREEN_LED | BLUE_LED)) | led;
}


static void set_player_leds(uint32_t leds)
{
    GPIO_PORTB_DATA_R =
        (GPIO_PORTB_DATA_R & ~LEDS) | leds;
}


static void clear_round(void)
{
    player1.false_start = 0U;
    player2.false_start = 0U;

    player1.valid_hit = 0U;
    player2.valid_hit = 0U;

    winner = 0U;
}


static void reset_game(uint32_t now)
{
    game_state = STATE_IDLE;

    clear_round();

    player1.edge_phase = STATE_IDLE;
    player2.edge_phase = STATE_IDLE;

    set_onboard_led(0U);
    set_player_leds(0U);

    last_blink_time = now;
}


static void start_round(uint32_t now)
{
    clear_round();

    set_onboard_led(RED_LED);
    set_player_leds(0U);

    srand(now);

    ready_delay = READY_MIN_MS +
        (uint32_t)rand() %
        (READY_MAX_MS - READY_MIN_MS + 1U);

    ready_start_time = now;
    game_state = STATE_READY;
}


/* Compare timestamps using unsigned timer arithmetic. */
static uint8_t is_tie(uint32_t time1, uint32_t time2)
{
    return ((uint32_t)(time1 - time2) <= TIE_TOLERANCE_MS) ||
           ((uint32_t)(time2 - time1) <= TIE_TOLERANCE_MS);
}


static void resolve_false_start(void)
{
    if (player1.false_start && player2.false_start)
    {
        if (player1.edge_time == player2.edge_time)
        {
            winner = 0U;
        }
        else if ((int32_t)(player1.edge_time -
                           player2.edge_time) < 0)
        {
            winner = 2U;
        }
        else
        {
            winner = 1U;
        }
    }
    else
    {
        winner = player1.false_start ? 2U : 1U;
    }

    game_state = STATE_FALSE_START;
}


static void resolve_winner(void)
{
    if (player1.valid_hit && player2.valid_hit)
    {
        if (is_tie(player1.edge_time, player2.edge_time))
        {
            game_state = STATE_TIE;
            return;
        }

        if ((int32_t)(player1.edge_time -
                      player2.edge_time) < 0)
        {
            winner = 1U;
        }
        else
        {
            winner = 2U;
        }
    }
    else
    {
        winner = player1.valid_hit ? 1U : 2U;
    }

    game_state = STATE_LOCKOUT;
}


/* Non-blocking game state machine. */
static void game_update(void)
{
    uint32_t now = count_ms;
    uint32_t leds;

    uint8_t sw1_event = 0U;
    uint8_t sw2_event = 0U;

    uint8_t player1_event = 0U;
    uint8_t player2_event = 0U;

    /* Sample buttons every 10 ms. */
    if ((now - last_debounce_time) >= DEBOUNCE_INTERVAL_MS)
    {
        last_debounce_time = now;

        sw1_event = button_debounce(
            &GPIO_PORTF_DATA_R,
            &GPIO_PORTF_ICR_R,
            &GPIO_PORTF_IM_R,
            SW1,
            &sw1);

        sw2_event = button_debounce(
            &GPIO_PORTF_DATA_R,
            &GPIO_PORTF_ICR_R,
            &GPIO_PORTF_IM_R,
            SW2,
            &sw2);

        player1_event = button_debounce(
            &GPIO_PORTE_DATA_R,
            &GPIO_PORTE_ICR_R,
            &GPIO_PORTE_IM_R,
            SWITCH1,
            &player1.button);

        player2_event = button_debounce(
            &GPIO_PORTB_DATA_R,
            &GPIO_PORTB_ICR_R,
            &GPIO_PORTB_IM_R,
            SWITCH2,
            &player2.button);
    }

    /* SW2 resets the game from any state. */
    if (sw2_event)
    {
        reset_game(now);
        return;
    }

    switch (game_state)
    {
        case STATE_IDLE:

            if ((now - last_blink_time) >= LED_BLINK_MS)
            {
                last_blink_time = now;
                GPIO_PORTF_DATA_R ^= BLUE_LED;
            }

            if (sw1_event)
                start_round(now);

            break;


        case STATE_READY:

            set_onboard_led(RED_LED);

            if (player1_event &&
                player1.edge_phase == STATE_READY)
            {
                player1.false_start = 1U;
            }

            if (player2_event &&
                player2.edge_phase == STATE_READY)
            {
                player2.false_start = 1U;
            }

            if (player1.false_start || player2.false_start)
            {
                if (!debounce_pending())
                    resolve_false_start();
            }
            else if (!debounce_pending() &&
                     (now - ready_start_time >= ready_delay))
            {
                go_start_time = now;

                set_onboard_led(GREEN_LED);

                game_state = STATE_GO;
            }

            break;


        case STATE_GO:

            set_onboard_led(GREEN_LED);

            if (player1_event &&
                player1.edge_phase == STATE_GO &&
                (player1.edge_time - go_start_time <
                 GO_TIMEOUT_MS))
            {
                player1.valid_hit = 1U;
            }

            if (player2_event &&
                player2.edge_phase == STATE_GO &&
                (player2.edge_time - go_start_time <
                 GO_TIMEOUT_MS))
            {
                player2.valid_hit = 1U;
            }

            if (player1.valid_hit || player2.valid_hit)
            {
                if (!debounce_pending())
                    resolve_winner();
            }
            else if (!debounce_pending() &&
                     (now - go_start_time >= GO_TIMEOUT_MS))
            {
                winner = 0U;
                game_state = STATE_LOCKOUT;
            }

            break;


        case STATE_LOCKOUT:

            leds = 0U;

            if (winner == 1U)
            {
                leds = RED_LED1 | YELLOW_LED2;
            }
            else if (winner == 2U)
            {
                leds = RED_LED2 | YELLOW_LED1;
            }

            set_onboard_led(winner == 0U ? BLUE_LED : 0U);
            set_player_leds(leds);
            break;


        case STATE_TIE:

            set_onboard_led(0U);
            set_player_leds(RED_LED1 | RED_LED2);

            break;


        case STATE_FALSE_START:

            leds = 0U;

            if (player1.false_start)
                leds |= YELLOW_LED1;

            if (player2.false_start)
                leds |= YELLOW_LED2;

            if (winner == 1U)
                leds |= RED_LED1;

            if (winner == 2U)
                leds |= RED_LED2;

            set_onboard_led(0U);
            set_player_leds(leds);

            break;


        default:

            reset_game(now);
            break;
    }
}


int main(void)
{
    pll_configure();
    PortE_Init();
    PortB_Init();
    PortF_Init();
    SysTick_SetPeriodAndStart(
        SYSTEM_CLOCK_HZ,
        SYSTEM_TICK_MS);
    SysTick_EnableInterrupt(1U);
    while (1)
    {
        game_update();
    }
}
