# Google service-account key

`google_sa_key.pem` is gitignored and must exist before the firmware will
build. Extract it from the service-account JSON key downloaded from the Google
Cloud console:

```bash
python3 -c "import json,sys; print(json.load(open(sys.argv[1]))['private_key'],end='')" \
    service_account.json > main/certs/google_sa_key.pem
```

The matching `client_email` from the same JSON goes into
`CONFIG_GOOGLE_SA_CLIENT_EMAIL` (see `sdkconfig.defaults.local`), and the
spreadsheet must be shared with that address — **Editor** if `/settarget` and
`/updategold` are to work, Viewer for the read-only commands.
