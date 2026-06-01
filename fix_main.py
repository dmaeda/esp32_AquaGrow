import re

path = r'c:\projetos\ESP\github\aquarium_esp32\main\main.c'
with open(path, 'r', encoding='utf-8') as f:
    content = f.read()

# Anchor on the unique lines before and after the corrupt block:
# Before: ESP_ERROR_CHECK(io_manager_task_init());
# After:  xTaskCreate(update_temperature,
# Replace everything between them with the single correct init call.
pattern = (
    r'(ESP_ERROR_CHECK\(io_manager_task_init\(\)\);)'
    r'[\s\S]*?'
    r'(?=\txTaskCreate\(update_temperature,)'
)

replacement = (
    'ESP_ERROR_CHECK(io_manager_task_init());\n'
    '\n'
    '\tESP_ERROR_CHECK(esp_temperature_control_init(\n'
    '\t\tESP_TEMPERATURE_CONTROL_DEFAULT_MIN_C,\n'
    '\t\tESP_TEMPERATURE_CONTROL_DEFAULT_MAX_C,\n'
    '\t\ton_min_temperature_reached,\n'
    '\t\tNULL,\n'
    '\t\ton_max_temperature_reached,\n'
    '\t\tNULL,\n'
    '\t\ton_normal_temperature,\n'
    '\t\tNULL));\n'
    '\t'
)

new_content, n = re.subn(pattern, replacement, content, flags=re.DOTALL)
if n == 0:
    print('ERROR: pattern not matched - file unchanged')
else:
    with open(path, 'w', encoding='utf-8') as f:
        f.write(new_content)
    print(f'Fixed: {n} replacement(s) made')
