// main class name must be MppRunner for execution on the multicore server.
// don't submit this class! it's only for multicore execution
//
// to execute: compile all .java files and place .class files in shared dir
// server will generate mpp.out file with results (standard output + error)
// to execute again: delete mpp.out

import java.io.IOException;
import java.util.ArrayList;
import java.util.Arrays;

class MppRunner
{
    // Write command to run pn server here
    // private static final String COMMAND = "docker run --pull always --user root --rm --privileged doocksxi95/multicore_prog_fp:build_test_2";
    // private static final String DOCKER_RUN_PREFIX = "docker run --pull always --user root --rm --privileged doocksxi95/multicore_prog_fp:";
    private static final String DOCKER_RUN_PREFIX = "docker run --user root --rm --privileged doocksxi95/multicore_prog_fp:";
    private static final String DOCKER_IMAGE_TAG = "final_sub_v2" + " ";
    private static final String DOCKER_PULL = "docker pull doocksxi95/multicore_prog_fp:" + DOCKER_IMAGE_TAG;
    private static final String CORE_COUNT = "--explicit-core-count 80" + " ";
    private static final String CORE_SET = "--explicit-core-set 11-90" + " ";
    private static final String BENCHMARKS = "--run-ycsb true --run-tpcc false" + " ";
    private static final String YCSB_NO_CONT = "--ycsb-workload no_cont" + " ";
    private static final String YCSB_READ_CONT = "--ycsb-workload read_cont" + " ";
    private static final String COMMAND_BASELINE_NO_CONT = DOCKER_RUN_PREFIX + DOCKER_IMAGE_TAG + BENCHMARKS + CORE_COUNT + CORE_SET + YCSB_NO_CONT;
    private static final String COMMAND_BASELINE_READ_CONT = DOCKER_RUN_PREFIX + DOCKER_IMAGE_TAG + BENCHMARKS + CORE_COUNT + CORE_SET + YCSB_READ_CONT;
    private static final String COMMAND_READ_COALESCE_NO_CONT = DOCKER_RUN_PREFIX + DOCKER_IMAGE_TAG + BENCHMARKS + CORE_COUNT + CORE_SET + YCSB_NO_CONT + "--rr-flag -DRR_READ_COALESCE";
    private static final String COMMAND_READ_COALESCE_READ_CONT = DOCKER_RUN_PREFIX + DOCKER_IMAGE_TAG + BENCHMARKS + CORE_COUNT + CORE_SET + YCSB_READ_CONT + "--rr-flag -DRR_READ_COALESCE";
    private static final String COMMAND_MVCC_NO_CONT = DOCKER_RUN_PREFIX + DOCKER_IMAGE_TAG + BENCHMARKS + CORE_COUNT + CORE_SET + YCSB_NO_CONT + "--rr-flag -DRR_MVCC";
    private static final String COMMAND_MVCC_READ_CONT = DOCKER_RUN_PREFIX + DOCKER_IMAGE_TAG + BENCHMARKS + CORE_COUNT + CORE_SET + YCSB_READ_CONT + "--rr-flag -DRR_MVCC";
    private static final String COMMAND_RW_LEASE_NO_CONT = DOCKER_RUN_PREFIX + DOCKER_IMAGE_TAG + BENCHMARKS + CORE_COUNT + CORE_SET + YCSB_NO_CONT + "--rr-flag -DRR_RW_LEASE";
    private static final String COMMAND_RW_LEASE_READ_CONT = DOCKER_RUN_PREFIX + DOCKER_IMAGE_TAG + BENCHMARKS + CORE_COUNT + CORE_SET + YCSB_READ_CONT + "--rr-flag -DRR_RW_LEASE";
    // private static final String COMMAND = "docker ps -a";
    // private static final String COMMAND = "docker image ls";

    public static void main(String args[])
    {
        System.out.println("Pulling image:");
        try {
            runCommand(DOCKER_PULL);
        } catch (IOException e) {
            e.printStackTrace();
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            e.printStackTrace();
        }
        
        String[] commands = {
                COMMAND_BASELINE_NO_CONT,
                COMMAND_BASELINE_READ_CONT,
                COMMAND_READ_COALESCE_NO_CONT,
                COMMAND_READ_COALESCE_READ_CONT,
                COMMAND_MVCC_NO_CONT,
                COMMAND_MVCC_READ_CONT,
                COMMAND_RW_LEASE_NO_CONT,
                COMMAND_RW_LEASE_READ_CONT
        };
        // int chosenCommand = 0;
        // System.out.println("Running command:");
        // System.out.println(commands[chosenCommand] + "\n--------------------------------------");
        // try {
        //     runCommand(commands[chosenCommand]);
        // } catch (IOException e) {
        //     e.printStackTrace();
        // } catch (InterruptedException e) {
        //     Thread.currentThread().interrupt();
        //     e.printStackTrace();
        // }
        for (String command : commands) {
            System.out.println("Running command:");
            System.out.println(command + "\n--------------------------------------");
            try {
                runCommand(command);
            } catch (IOException e) {
                e.printStackTrace();
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
                e.printStackTrace();
            }    
        }
        

    }

    private static void runCommand(String command) throws IOException, InterruptedException
    {
        ArrayList<String> commandAsList = new ArrayList<>(Arrays.asList(command.split(" ")));
        Process process = new ProcessBuilder(commandAsList)
                .inheritIO()
                .start();

        int exitCode = process.waitFor();
        System.out.println("Process exited with code: " + exitCode);
    }
}