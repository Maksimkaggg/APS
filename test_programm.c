
#include <stdint.h>
#include "platform.h"

static volatile uint32_t input_number = 0;
static volatile uint32_t digit_count = 0;
static volatile uint32_t release_code = 0;
static volatile uint8_t input_digits[10];


/* Преобразование скан-кода в цифру */
static int get_digit(uint32_t code)
{
    switch (code)
    {
        case 0x45: return 0;
        case 0x16: return 1;
        case 0x1E: return 2;
        case 0x26: return 3;
        case 0x25: return 4;
        case 0x2E: return 5;
        case 0x36: return 6;
        case 0x3D: return 7;
        case 0x3E: return 8;
        case 0x46: return 9;
        default:   return -1;
    }
}


/* Подсчёт единичных битов */
static uint32_t count_ones(uint32_t number)
{
    uint32_t count = 0;

    while (number != 0)
    {
        count += number & 1u;
        number >>= 1;
    }

    return count;
}


/* Перевод числа в десятичную строку без деления */
static void number_to_string(uint32_t number, char *buffer)
{
    uint32_t powers[10] = {
        1000000000u, 100000000u,
        10000000u, 1000000u,
        100000u, 10000u,
        1000u, 100u, 10u, 1u
    };

    uint32_t started = 0;
    uint32_t pos = 0;

    for (uint32_t i = 0; i < 10; i++)
    {
        uint32_t digit = 0;

        while (number >= powers[i])
        {
            number -= powers[i];
            digit++;
        }

        if (digit != 0 || started || i == 9)
        {
            buffer[pos++] = '0' + digit;
            started = 1;
        }
    }

    buffer[pos] = '\0';
}


/* Вывод строки на VGA */
static void vga_print(const char *str, uint32_t position)
{
    while (*str != '\0')
    {
        vga.char_map[position++] = (uint8_t)*str++;
    }
}


/* Вывод результата */
static void show_result(uint32_t number, uint32_t result)
{
    char number_str[11];
    char result_str[11];

    number_to_string(number, number_str);
    number_to_string(result, result_str);

    for (uint32_t i = 0; i < 160; i++)
    {
        vga.char_map[i] = ' ';
    }

    vga_print("Input: ", 0);
    vga_print(number_str, 7);

    vga_print("Number of ones: ", 80);
    vga_print(result_str, 96);
}


/* Основная функция */
int main(void)
{
    for (uint32_t i = 0; i < 160; i++)
    {
        vga.char_map[i] = ' ';
    }

    vga_print("Enter decimal number:", 0);
    vga_print("Press ENTER to calculate", 80);

    while (1)
    {
        /* Ожидание прерываний */
    }

    return 0;
}


/* Обработчик прерываний */
void int_handler(void)
{
    uint32_t code = ps2_ptr->scan_code;

    /* F0 — начало последовательности отпускания клавиши */
    if (code == 0xF0)
    {
        release_code = 1;
        return;
    }

    /* Игнорируем скан-код отпущенной клавиши */
    if (release_code)
    {
        release_code = 0;
        return;
    }

    /* Получаем цифру */
    int digit = get_digit(code);

    if (digit >= 0)
    {
        if (digit_count < 10 &&
            (input_number < 429496729u ||
             (input_number == 429496729u && digit <= 5)))
        {
            input_digits[digit_count] = (uint8_t)digit;

            input_number =
                (input_number << 3) +
                (input_number << 1) +
                (uint32_t)digit;

            digit_count++;
        }

        return;
    }

    /* Enter — вычисление результата */
    if (code == 0x5A)
    {
        if (digit_count > 0)
        {
            uint32_t result = count_ones(input_number);

            show_result(input_number, result);

            input_number = 0;
            digit_count = 0;
        }

        return;
    }

    /* Backspace — удаление последней цифры */
    if (code == 0x66)
    {
        if (digit_count > 0)
        {
            digit_count--;
            input_number = 0;

            for (uint32_t i = 0; i < digit_count; i++)
            {
                input_number =
                    (input_number << 3) +
                    (input_number << 1) +
                    input_digits[i];
            }
        }
    }
}
