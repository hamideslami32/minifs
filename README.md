# minifs — فایل‌سیستم درون‌حافظه‌ای با FUSE

پروژه‌ی ۱۷ درس اصول سیستم‌های کامپیوتری، به زبان C با libfuse 3.

minifs یک فایل‌سیستم است که در فضای کاربر اجرا می‌شود و همه‌چیز را در RAM نگه می‌دارد.
بعد از mount روی یک پوشه، برنامه‌هایی مثل `ls`، `cp` و `vim` مثل یک دیسک معمولی با آن کار می‌کنند.

خلاصه‌ی کل پروژه در [docs/OVERVIEW.md](docs/OVERVIEW.md) است.

## پیش‌نیاز

| سیستم | راه اجرا |
|---|---|
| لینوکس (Debian / Ubuntu / Fedora) | مستقیم |
| ویندوز ۱۰ و ۱۱ | داخل **WSL2**: در PowerShell (Administrator) بزنید `wsl --install -d Ubuntu` |
| مک | داخل یک ماشین مجازی لینوکس |

## نصب، دمو و تست

```bash
unzip minifs-submission.zip -d ~ && cd ~/minifs
bash setup.sh      # نصب پیش‌نیازها و ساخت (یک بار)
bash demo.sh       # دموی مرحله‌به‌مرحله، با Enter
make test          # ۴۴ تست
```

در WSL فایل دانلودشده در `/mnt/c/Users/<نام>/Downloads/` است.

## اجرای دستی

```bash
mkdir -p ~/mnt
./minifs -f -o maxsize=16,image=$HOME/my.img ~/mnt
```

در یک ترمینال دیگر با `~/mnt` کار کنید. برای بستن، Ctrl+C بزنید یا `fusermount3 -u ~/mnt` را اجرا کنید.

| گزینه | معنی |
|---|---|
| `-o maxsize=MB` | سقف ظرفیت (پیش‌فرض ۶۴) |
| `-o image=FILE` | ذخیره‌ی درخت هنگام بستن و بارگذاری هنگام شروع |
| `-f` | برنامه در همان ترمینال می‌ماند |
| `-d` | هر درخواست کرنل را چاپ می‌کند |

## امکانات

- فایل و پوشه: ساختن، خواندن، نوشتن، حذف، تغییر نام و truncate
- symlink، `chmod`، `chown`، تغییر زمان‌ها و `df`
- سهمیه با `maxsize`: عبور از سقف خطای `No space left on device` می‌دهد
- ماندگاری با `image`
- اعمال واقعی مجوزها

## مشکلات رایج

| پیام | راه‌حل |
|---|---|
| `Device or resource busy` هنگام unmount | یک ترمینال هنوز داخل پوشه است. `cd ~` و دوباره امتحان کنید. |
| `Transport endpoint is not connected` | برنامه بسته شده ولی mount مانده است. `fusermount3 -u ~/mnt` را بزنید. |
| `Permission denied` بعد از اجرا با `sudo` | بدون `sudo` اجرا کنید و فایل image قبلی را پاک کنید. |
| بعد از بستن، فایل‌های دیگری در پوشه دیده می‌شود | mount پوشه را فقط می‌پوشاند. آن فایل‌ها از قبل روی دیسک بودند. |

## فایل‌ها

```
minifs/
├── src/minifs.c          کل پیاده‌سازی
├── Makefile              make، make test، make debug
├── setup.sh              نصب و ساخت
├── demo.sh               دمو
├── tests/run_tests.sh    ۴۴ تست
└── docs/
    ├── OVERVIEW.md       خلاصه‌ی پروژه
    ├── DESIGN.md         طراحی
    ├── TEST_PLAN.md      فهرست تست‌ها
    ├── report.pdf        گزارش
    └── run-guide.pdf     راهنمای اجرا
```

## منابع

- IOFS documentation (GWDG): مستندات یک ابزار مبتنی بر FUSE، با توضیح ساختار FUSE: https://gwdg.github.io/iofs/book/
- Linux Storage Stack Diagramm (Thomas-Krenn): جایگاه VFS و FUSE در کرنل: https://www.thomas-krenn.com/de/wiki/Linux_Storage_Stack_Diagramm
- ویدیوی FUSE (File system in userspace) tutorial: https://www.youtube.com/watch?v=LZCILvr5tUk
- ویدیوی FUSE – what? why? where? (Eva Osherovsky): https://www.youtube.com/watch?v=1zvOdR02hk4
