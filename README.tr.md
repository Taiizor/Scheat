<div align="center">

# Scheat

**Dosyalarınızın içine bakan kayıpsız sıkıştırma**

[![CI](https://github.com/Taiizor/Scheat/actions/workflows/ci.yml/badge.svg)](https://github.com/Taiizor/Scheat/actions/workflows/ci.yml)
[![Lisans: MIT](https://img.shields.io/badge/lisans-MIT-blue.svg)](LICENSE)
[![Biçim: v1](https://img.shields.io/badge/biçim-v1-informational.svg)](docs/FORMAT.md)

[Kurulum](#kurulum) · [Kullanım](#kullanım) · [Kütüphaneler](#kütüphaneler) · [Karşılaştırmalar](docs/BENCHMARKS.md) · [Nasıl çalışır?](#nasıl-çalışır) · [English](README.md)

</div>

Alışılmış sıkıştırıcılar PDF, Word, Excel, PNG veya JPEG dosyalarında pek bir şey yapamaz, çünkü bu
dosyaların içi zaten sıkışıktır. Scheat onları açar, gerçek içeriklerini modeller ve açarken **bit bit
aynısını** geri kurar.

<!-- bench:summary -->
<!-- /bench:summary -->

- **İçine baktığı türler:** ZIP ve ZIP tabanlı her şey (DOCX, XLSX, PPTX, ODT, EPUB, JAR, APK, …), PDF,
  PNG, gzip, JPEG, GIF ve base64; iç içe olsalar bile.
- **Verinin gerçek türüne göre modeller:** metin, tablo, ikili kayıt, resim, ses, program.
- **0'dan 9'a düzeyler**, hızlıdan çok küçüğe.
- **Dört yerel uygulama:** C, Rust, Go ve C#. Bağımlılık yok, sarmalayıcı yok; hepsi birebir aynı
  dosyayı üretir.
- **Güvenli:** Açılan her şey sıkıştırma sırasında geri kurulup karşılaştırılır, her arşivde sağlama
  değeri vardır, açıcı rastgele bozuk dosyalarla sürekli sınanır, sınırlar sıkıştırma bombalarına karşı
  korur.

> [!NOTE]
> Scheat; boyutun süreden önemli olduğu arşiv, yedek ve dağıtım işleri içindir. Saniyede yüzlerce
> megabayt gerekiyorsa [zstd](https://github.com/facebook/zstd) veya [lz4](https://github.com/lz4/lz4)
> kullanın. [Scheat'in kaybettiği yerler](docs/BENCHMARKS.md#where-scheat-loses) de kazandığı yerler kadar
> açık yazılıdır.

## Kurulum

**Komut satırı aracı:** [Sürümler sayfasından](https://github.com/Taiizor/Scheat/releases) indirin ya da
derleyin (CMake ve bir C11 derleyicisi gerekir):

```sh
git clone https://github.com/Taiizor/Scheat && cd Scheat
cmake -S c -B build && cmake --build build --config Release --parallel
sudo cmake --install build
```

**Kütüphaneler**

| | |
|---|---|
| Rust | `cargo add scheat` |
| Go | `go get github.com/Taiizor/Scheat/go` |
| C# / .NET | `dotnet add package Scheat` |
| C / C++ | `find_package(scheat)`, `Scheat::scheat` ile bağlayın |

## Kullanım

```sh
scheat compress rapor.pdf               # -> rapor.pdf.scheat (düzey 5)
scheat compress -9 fotograflar/         # -> fotograflar.scheat, bütün klasör, en küçük boyut
scheat decompress fotograflar.scheat    # aç
scheat list fotograflar.scheat          # içinde ne var?
scheat test fotograflar.scheat          # sağlam mı?
tar c src | scheat c -3 > src.scheat    # boru hattıyla da çalışır
```

Girdi dosyaları asla silinmez, `--force` verilmedikçe hiçbir şeyin üzerine yazılmaz. Ayrıntılar için
`scheat --help`.

### Hangi düzey?

<!-- bench:levels -->
<!-- /bench:levels -->

Açmak da yaklaşık sıkıştırmak kadar bellek ister. İş parçacığı sayısı sonucu hiçbir zaman değiştirmez.

## Kütüphaneler

```rust
// Rust
let packed = scheat::compress(&data, &scheat::Options::default().level(7))?;
let original = scheat::decompress(&packed)?;
```

```go
// Go
packed, err := scheat.Compress(data, &scheat.Options{Level: 7})
original, err := scheat.Decompress(packed, nil)
```

```csharp
// C#
byte[] packed = ScheatCodec.Compress(data, new ScheatOptions { Level = 7 });
byte[] original = ScheatCodec.Decompress(packed);
```

C arayüzü [`c/include/scheat.h`](c/include/scheat.h) dosyasında açıklanır. Güvenmediğiniz verileri
açarken her kütüphanede bulunan çıktı ve bellek sınırlarını kullanın.

## Nasıl çalışır?

1. **Aç.** Verinin içindeki sıkışık akışlar bulunur ve çözülür. Birebir geri kurabilmek için Scheat, o
   akışı yazan programın kararlarını tahmin eder ve yalnızca farkları saklar; bu çoğu zaman birkaç yüz
   bayttır. Birebir kurulamayan akışa dokunulmaz.
2. **Dönüştür.** Programlardaki çağrı adresleri mutlak hâle getirilir, uzun tekrarlar çıkarılır.
3. **Tanı.** Her 32 KB'ta bir neye baktığına karar verir: metin, kayıt, piksel, ses örneği ya da gürültü.
4. **Tahmin et ve kodla.** 1-5. düzeyler LZMA geleneğinde bir sözlük kodlayıcı kullanır. 6-9. düzeylerde
   PAQ geleneğinde çok sayıda küçük model her bit için oy verir. Resim ve ses, komşularından tahmin
   edilir.

Ayrıntılar [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md), dosya biçimi
[docs/FORMAT.md](docs/FORMAT.md) belgesinde (İngilizce).

## Güvenilir mi?

- Bir akış ancak geri kurulup karşılaştırıldıktan sonra açılmış sayılır. Ardından bütün adım geri alınıp
  bir kez daha karşılaştırılır.
- Her çerçeve, özgün verinin 64 bitlik sağlama değerini taşır.
- Komut satırı aracı 1-5. düzeylerde her zaman, yavaş olan 6-9. düzeylerde `--verify` ile kendi çıktısını
  açıp girdiyle karşılaştırır; ancak ondan sonra başarı bildirir.
- Dört dildeki dört uygulama aynı baytları üretmek zorundadır. Binlerce bozuk ve kasten hazırlanmış
  girdiyle karşılaştırılmaları, sıradan testlerin kaçırdığı hataları şimdiden ortaya çıkardı.
- Bellek, tanımsız davranış ve iş parçacığı denetleyicileri ile rastgele girdi testleri, test paketinin parçasıdır.

Yine de 1.0 genç bir sürümdür. Her arşivde olduğu gibi, **yerine koyamayacağınız şeylerin ikinci bir
kopyasını saklayın**.

## Katkı

Hata bildirimleri ve kötü sıkışan dosyalar özellikle değerlidir. Bkz. [CONTRIBUTING.md](CONTRIBUTING.md),
[SECURITY.md](SECURITY.md) (İngilizce).

## Lisans

[MIT](LICENSE) © 2026 Taiizor
