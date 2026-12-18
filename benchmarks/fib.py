def fibonacci(num):
    # check if num is less than 0 it will return none
    if num < 0:
        return 0

    # check if num between 1, 0 it will return num
    elif num < 2:
        return num

    # return the fibonacci of num - 1 & num - 2
    return fibonacci(num - 1) + fibonacci(num - 2)


fib = fibonacci(36)

print("Fibonacci(36):", fib)