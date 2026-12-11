# CPU-время разбора Liquid в режиме warn

Стенд запускает отдельные процессы MRI 3.2.11 с `--disable-yjit`, `error_mode: :warn` и `line_numbers: true`. Каждый процесс проверяет версию и реальный путь загруженных библиотек, ожидаемый результат рендера и отсутствие предупреждений на каждом fixture. Библиотеки C собираются с `-O2 -g` в отдельные каталоги. Для каждой операции после 150 прогревочных вызовов замеряется пять блоков по 2400 вызовов. Принудительный GC выполняется перед блоком, обычный GC работает внутри блока. Время берётся из `CLOCK_PROCESS_CPUTIME_ID`. Соседние процессы одной пары привязаны к одному логическому CPU. Порядок внутри пары меняется в каждой следующей паре.

В `--scope criteria` входят `short_lookups/filter_arguments`, `short_lookups/flat` и `short_lookups/nested` из `workloads.rb` и `mixed/catalog` из `parse_cpu_catalog.json`. Шаблон, данные и ожидаемый результат `mixed/catalog` перенесены из исторического `mixed.rb` с сохранением SHA-256 fixture. `--scope all` добавляет пустой шаблон, текст, lookup без фильтра, `if true` и `for item in items`. В теле обоих управляющих тегов только текст. Заголовок `for` содержит обязательное имя коллекции.

## Исходные серии

Команды выполняются из корня проекта. Для сборки и запуска нужны Linux, Bash, Git, стандартные утилиты GNU, GCC, Make, Python 3.10+ и `taskset`. Выберите свободный CPU из доступных процессу через `--cpu`. По умолчанию используется CPU 6.

Стенд использует локальные зависимости. Пути по умолчанию указаны относительно корня репозитория. Чтобы использовать другое расположение, экспортируйте соответствующие переменные с путями к подготовленным зависимостям.

| Переменная | Путь по умолчанию | Содержимое |
| --- | --- | --- |
| `PARSE_CPU_INPUTS` | `tmp/bench-warn` | Для 4+C в `legacy/` нужны распакованные `liquid-4.0.3` и `liquid-c-4.0.0` и их одноимённые архивы `.gem`. В `gems32/` нужен каталог RubyGems с StringScanner 3.0.5, собранным для MRI 3.2.11. |
| `PARSE_CPU_RUBY` | `runtime32/bin/ruby` внутри `PARSE_CPU_INPUTS` | Исполняемый файл MRI 3.2.11 с заголовками для сборки расширений. |
| `PARSE_CPU_LIQUID` | `tmp/bundle33/ruby/3.3.0/bundler/gems/liquid-4e39ae4cc3da` | Дерево Liquid 5.14.0 с `lib/liquid.rb`. |
| `PARSE_CPU_STRSCAN_SRC` | `tmp/ruby-src/ruby-3.4.1/ext/strscan` | Исходники StringScanner 3.1.2 (`strscan.c`, `extconf.rb`, `lib/`). |
| `PARSE_CPU_BIGDECIMAL_GEMS` | `tmp/bundle33/ruby/3.3.0` | Каталог RubyGems с исходниками в `gems/bigdecimal-4.1.3/` и архивом `cache/bigdecimal-4.1.3.gem`. |
| `PARSE_CPU_DIR` | `tmp/parse-cpu` | Каталог сборок. |

Скрипт перекомпилирует StringScanner 3.1.2 и BigDecimal 4.1.3 без установки gem. StringScanner 3.1.2 удовлетворяет зависимостям исторических gemspec, в lockfile указан 3.1.7. Для 4+C используется локальный StringScanner 3.0.5 и совместимость с удалённым API taint через `Object#tainted?` и `String#untaint`. Liquid 5 использует одинаковые зависимости во всех четырёх вариантах. При прямой загрузке исходников MRI предоставляет Base64 0.1.1 вместо 0.2.0 из lockfile. Base64-фильтров в fixture нет.

```bash
bash performance/parse_cpu_build.sh legacy strscan bigdecimal c500=v5.0.0 c511=v5.1.1 c514=v5.1.4
p=performance/parse_cpu_pairs.py
out=tmp/parse-cpu/raw
python3 "$p" run legacy:4.0.0 c514:5.1.4 "$out/c514-legacy-10.jsonl" --pairs 10
python3 "$p" run legacy:4.0.0 c514:5.1.4 "$out/c514-legacy-8.jsonl" --pairs 8
python3 "$p" run legacy:4.0.0 pure:none "$out/pure-legacy.jsonl"
python3 "$p" run legacy:4.0.0 c500:5.0.0 "$out/c500-legacy.jsonl"
python3 "$p" run legacy:4.0.0 c511:5.1.1 "$out/c511-legacy.jsonl"
python3 "$p" run legacy:4.0.0 c514:5.1.4 "$out/c514-legacy-render.jsonl" --phase render --scope criteria
python3 "$p" run legacy:4.0.0 c514:5.1.4 "$out/c514-legacy-parse-render.jsonl" --phase parse_render --scope criteria
python3 "$p" summary "$out"/*.jsonl
```

Стенд берёт медиану пяти блоков внутри каждого процесса, считает изменение правой стороны относительно левой внутри каждой пары и выводит медиану этих изменений и полный диапазон. Исходный JSONL сохраняет пять замеров CPU, аллокаций и количества сборок мусора на операцию, версию и путь каждой библиотеки, SHA-256 расширения и fixture, номер и порядок пары. Существующие каталоги сборок и файлы результатов защищены от перезаписи. Для отдельного прогона задайте абсолютный `PARSE_CPU_DIR` перед сборкой и замерами.

## Следующая стадия

Укажите предыдущий этап как git ref и измените версию в аргументах, если она поменялась. `WORKTREE` копирует файлы текущего состояния из `lib` и `ext` с учётом исключений Git. В `source.txt` такой сборки сохраняются HEAD и хеши скопированных файлов. Для прогона из двух git ref укажите второй ref вместо `WORKTREE`.

```bash
bash performance/parse_cpu_build.sh stage-prev=v5.1.4 candidate=WORKTREE
p=performance/parse_cpu_pairs.py
out=tmp/parse-cpu/raw
python3 "$p" run stage-prev:5.1.4 candidate:5.1.5 "$out/stage-prev-candidate-parse.jsonl" --scope criteria
python3 "$p" run legacy:4.0.0 candidate:5.1.5 "$out/legacy-candidate-10.jsonl" --pairs 10 --scope criteria
python3 "$p" run legacy:4.0.0 candidate:5.1.5 "$out/legacy-candidate-8.jsonl" --pairs 8 --scope criteria
python3 "$p" run c514:5.1.4 candidate:5.1.5 "$out/c514-candidate-render-10.jsonl" --phase render --pairs 10 --scope criteria
python3 "$p" run c514:5.1.4 candidate:5.1.5 "$out/c514-candidate-render-8.jsonl" --phase render --pairs 8 --scope criteria
python3 "$p" summary "$out/stage-prev-candidate-parse.jsonl" "$out"/legacy-candidate-*.jsonl "$out"/c514-candidate-render-*.jsonl
```

Порог parse считается по попарной медиане отдельно для каждого из четырёх fixture и в каждой серии против одновременно замеренного 4+C. Требование проекта `≤ +5%`. Rerender сравнивается с 5.1.4 на заранее разобранном шаблоне. `parse_render` доступен для отдельного измерения первого рендера вместе с разбором.

5.0.0 используется как историческая точка. Прямая компиляция снята в `1795d7a` после проблем с GC. В выводе тестовой матрицы строки `*-disabled-*` с нулём ошибок и failures означают успешный прогон с отключёнными путями C при загруженном расширении. Строки `*-pure-*` относятся к процессу без загрузки расширения.
