# Application HTTPS roots

The application TLS client trusts the five roots used for the ZombieOS website plus the DER certificates listed under `application/` in the parent `SHA256SUMS`. The installer and account services have separate root lists in `tools/build-tls`.

This snapshot comes from Mozilla's NSS 2.90 root data as distributed in Ubuntu's `ca-certificates` package `20260816ubuntu0.26.04.2`. The selected certificates were converted from the package's Mozilla PEM files. Their DER SHA-256 fingerprints and website trust were checked against Mozilla's included CA report on 2026-11-20. The build verifies the pinned files before compiling them into the image. To update them, review the current website trust status, distrust dates and constraints in the report and update the certificates and hashes together. [Mozilla included CA report](https://ccadb.my.salesforce-sites.com/mozilla/includedcacertificatereport)

The application bundle includes SSL.com's 2022 ECC and RSA TLS roots. The `www.example.com` regression uses the public ECC chain issued in September 2026, with a fixed verification date inside the leaf's validity period. [SSL.com certificate repository](https://www.ssl.com/repository/)

Mozilla Contributors. The root data is distributed under the Mozilla Public License 2.0, included in `LICENSE`.
