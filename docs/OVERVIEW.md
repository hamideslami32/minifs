# minifs در یک نگاه

## ۱. پروژه چیست؟

minifs یک فایل‌سیستم است که داده را به‌جای دیسک در **RAM** نگه می‌دارد و به‌جای کرنل در یک
**برنامه‌ی معمولی** اجرا می‌شود. این کار با **FUSE** ممکن شده است.

وقتی minifs روی پوشه‌ای مثل `~/mnt` سوار (mount) می‌شود، هر برنامه‌ای که در آن پوشه کار کند
(`ls`، `cp`، `vim`، ...) در واقع با کد ما حرف می‌زند.

قابلیت‌های اضافه: سهمیه‌ی ظرفیت (`-o maxsize=MB`)، ماندگاری (`-o image=FILE`) و اعمال مجوزها.

## ۲. FUSE

FUSE یک ماژول کرنل لینوکس است. درخواست‌هایی را که به پوشه‌ی mount‌شده می‌رسد از راه `/dev/fuse`
به برنامه‌ی ما می‌فرستد و جواب را برمی‌گرداند. خود FUSE چیزی ذخیره نمی‌کند و فقط پل است.

```
cat a.txt → کرنل (VFS ← ماژول fuse) → /dev/fuse → libfuse → minifs_read() → بایت‌ها از RAM
```

`libfuse` کتابخانه‌ای است که mount و خواندن از `/dev/fuse` را انجام می‌دهد. ما فقط یک جدول از تابع‌ها
(`struct fuse_operations`) به آن می‌دهیم.

## ۳. فایل‌ها

| فایل | کار |
|---|---|
| `src/minifs.c` | کل فایل‌سیستم |
| `Makefile` | `make` ساخت، `make test` تست، `make debug` نسخه با AddressSanitizer، `make clean` |
| `setup.sh` | بررسی لینوکس و sudo، نصب پیش‌نیازها با apt یا dnf، بررسی `/dev/fuse`، و `make` |
| `demo.sh` | دموی شش‌مرحله‌ای در `/tmp/minifs-demo` (اجرای بدون توقف: `DEMO_AUTO=1 bash demo.sh`) |
| `tests/run_tests.sh` | فایل‌سیستم را واقعاً mount می‌کند و ۴۴ تست را با دستورهای شل اجرا می‌کند |

### بخش‌های `src/minifs.c`

| بخش | محتوا |
|---|---|
| Data structures | `struct node` (هر فایل، پوشه یا symlink) و متغیر سراسری `fs` (ریشه، حجم مصرفی، سهمیه) |
| Node helpers | ساختن و آزاد کردن node، پیدا کردن فرزند، `attach` و `detach`، و `node_resize` که سهمیه را چک می‌کند |
| Path resolution | `lookup` (مسیر به node)، `resolve_parent` (پوشه‌ی پدر و نام آخر)، `make_child` |
| FUSE callbacks | `getattr`، `readdir`، `create`، `read`، `write`، `rename`، ... و جدول `minifs_ops` |
| Image file | `save_image` و `load_image` |
| Command line | خواندن گزینه‌ها، بارگذاری image، `fuse_main` و ذخیره در پایان |

### مراحل `demo.sh`

۱. mount  ۲. دستورهای عادی  ۳. خطاها و سهمیه  ۴. ماندگاری  ۵. `kill -9`  ۶. اجرای تست‌ها

## ۴. مسیر یک دستور

**`echo salam > ~/mnt/a.txt`** (فایل هنوز نیست):

1. `minifs_getattr` فایل را پیدا نمی‌کند و `-ENOENT` می‌دهد.
2. `minifs_create` با `make_child` یک node خالی می‌سازد و به ریشه وصل می‌کند.
3. `minifs_write` با `node_resize` جا باز می‌کند و بایت‌ها را کپی می‌کند.

**`cat ~/mnt/a.txt`:** `getattr` ← `open` ← `read`.

**`rmdir` روی پوشه‌ی پر:** `minifs_rmdir` مقدار `-ENOTEMPTY` برمی‌گرداند و کاربر
`Directory not empty` می‌بیند. یعنی کد ما شماره‌ی خطا را انتخاب می‌کند و کاربر پیام آشنای آن را می‌بیند.

## ۵. چرخه‌ی عمر

```
./minifs -f -o image=~/my.img ~/mnt
   ├─ خواندن گزینه‌ها و ساختن ریشه
   ├─ اگر image هست، بارگذاری آن (اگر خراب باشد، برنامه با خطا تمام می‌شود)
   ├─ fuse_main: جواب دادن به درخواست‌ها تا Ctrl+C یا fusermount3 -u
   ├─ ذخیره‌ی درخت در image
   └─ آزاد کردن حافظه
```

بدون `image` همه‌چیز با بستن برنامه پاک می‌شود. با `kill -9` فرصت ذخیره نیست و image قبلی سالم می‌ماند.

## ۶. رفتارهای گیج‌کننده

| چه دیدید | چرا |
|---|---|
| بعد از بستن، فایل‌های دیگری در پوشه پیدا شد | mount پوشه را **می‌پوشاند**، پاک نمی‌کند. آن فایل‌ها از قبل روی دیسک بودند. |
| `ls` در یک ترمینال دیگر چیز دیگری نشان می‌دهد | آن ترمینال قبل از mount داخل پوشه بوده است. `cd ~ && cd ~/mnt` |
| `Transport endpoint is not connected` | minifs بسته شده ولی mount مانده است. `fusermount3 -u ~/mnt` |
| بعد از `sudo` پیام `Permission denied` | mount مال root شده است. بدون `sudo` اجرا کنید و image را پاک کنید. |

قاعده: **اول mount، بعد `cd`. اول `cd ~`، بعد بستن. هیچ‌وقت `sudo`.**
