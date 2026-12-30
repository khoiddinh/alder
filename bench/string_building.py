# String building: see string_building.adr.
N = 1000000


def main():
    s = ""
    for i in range(N):
        s += str(i)
        s += ","
    digits = 0
    for c in s:
        if c != ",":
            digits += 1
    print(len(s), digits)


main()
