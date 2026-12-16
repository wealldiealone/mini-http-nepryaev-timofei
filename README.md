# Mini HTTP Server
##build\run
```bash
make
./server --port 8080 --root ./www

-GET(иначе 405)
-MIME
-защита path
-fork()
-чистка зомби


Tests:
Главная:
curl -i http://127.0.0.1:8080/
404:
curl -i http://127.0.0.1:8080/nope.html
403:
curl -i --path-as-is http://127.0.0.1:8080/../../etc/passwd
405:
curl -i -X POST http://127.0.0.1:8080/
Тип контента:
curl -I http://127.0.0.1:8080/имя тестового файла из папки www
